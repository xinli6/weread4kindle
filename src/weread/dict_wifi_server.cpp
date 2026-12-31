#include "weread/dict_wifi_server.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace wr {

namespace {

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            char hex[3] = {s[i + 1], s[i + 2], '\0'};
            char* endp = nullptr;
            long v = std::strtol(hex, &endp, 16);
            if (endp == hex + 2) {
                out.push_back(static_cast<char>(v));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string sanitize_dir_name(const std::string& raw) {
    std::string base = raw;
    size_t sl = base.find_last_of("/\\");
    if (sl != std::string::npos) base = base.substr(sl + 1);
    if (base.size() > 4 && base.compare(base.size() - 4, 4, ".zip") == 0) {
        base.resize(base.size() - 4);
    }
    std::string out;
    for (unsigned char c : base) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '.') out.push_back('_');
    }
    if (out.empty()) out = "wifi_dict";
    if (out.size() > 48) out.resize(48);
    return out;
}

void send_all(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, data + sent, len - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void send_http(int fd, int code, const char* status_text, const char* content_type, const std::string& body) {
    char hdr[512];
    int n = std::snprintf(
        hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "Cache-Control: no-store\r\n\r\n",
        code, status_text, content_type, body.size());
    if (n > 0) send_all(fd, hdr, static_cast<size_t>(n));
    if (!body.empty()) send_all(fd, body.data(), body.size());
}

const char* kUploadHtml = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>微信读书 Kindle · Wi-Fi 传词典</title>
<style>
body{font-family:-apple-system,BlinkMacSystemFont,sans-serif;max-width:560px;margin:24px auto;padding:0 16px;background:#f6f7f9;color:#222}
h1{font-size:20px;margin:0 0 6px}
.sub{color:#666;font-size:13px;margin-bottom:18px}
.card{background:#fff;border-radius:12px;padding:16px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.08)}
.card h2{font-size:15px;margin:0 0 10px}
input[type=file],input[type=text]{width:100%;box-sizing:border-box;padding:10px;border:1px solid #d0d5dd;border-radius:8px;font-size:14px;margin-bottom:10px}
button{width:100%;padding:11px;border:0;border-radius:8px;background:#111;color:#fff;font-size:15px;font-weight:600;cursor:pointer}
button:disabled{background:#999}
.bar{height:10px;background:#e5e7eb;border-radius:5px;overflow:hidden;margin:10px 0;display:none}
.bar>div{height:100%;width:0;background:#111;transition:width .15s}
.msg{font-size:13px;color:#333;white-space:pre-wrap;margin-top:6px}
ul{margin:6px 0 0;padding-left:18px;font-size:13px;color:#444}
</style></head><body>
<h1>微信读书 for Kindle · Wi-Fi 传词典</h1>
<div class="sub">上传任意 StarDict 词典压缩包（含 .ifo / .idx / .dict 或 .dict.dz），Kindle 自动解压生效</div>
<div class="card">
  <h2>方式 1：从手机 / 电脑上传 .zip 词典包</h2>
  <input id="f" type="file" accept=".zip">
  <button id="b1" onclick="uploadZip()">上传并安装到 Kindle</button>
  <div class="bar" id="bar"><div id="fill"></div></div>
  <div class="msg" id="m1"></div>
</div>
<div class="card">
  <h2>方式 2：粘贴 .zip 下载直链（网盘直链 / NAS / Alist / GitHub）</h2>
  <input id="u" type="text" placeholder="https://example.com/dict.zip">
  <button id="b2" onclick="importUrl()">让 Kindle 直接下载安装</button>
  <div class="msg" id="m2"></div>
</div>
<div class="card">
  <h2>Kindle 当前已加载词典</h2>
  <ul id="list"><li>加载中...</li></ul>
</div>
<script>
async function refreshList(){
  try{
    const r=await fetch('/status');const j=await r.json();
    const ul=document.getElementById('list');
    ul.innerHTML=(j.dicts&&j.dicts.length)?j.dicts.map(d=>'<li>'+d+'</li>').join(''):'<li>暂无本地词典</li>';
  }catch(e){}
}
function uploadZip(){
  const inp=document.getElementById('f');const m=document.getElementById('m1');
  if(!inp.files.length){m.textContent='请先选择一个 .zip 文件';return;}
  const file=inp.files[0];
  const btn=document.getElementById('b1');const bar=document.getElementById('bar');const fill=document.getElementById('fill');
  btn.disabled=true;bar.style.display='block';fill.style.width='0%';m.textContent='开始上传 '+file.name+' ...';
  const xhr=new XMLHttpRequest();
  xhr.open('POST','/upload?name='+encodeURIComponent(file.name));
  xhr.upload.onprogress=e=>{
    if(e.lengthComputable){
      const p=Math.round(e.loaded*100/e.total);
      fill.style.width=p+'%';
      m.textContent=(p<100)?('上传中 '+p+'% ('+(e.loaded/1048576).toFixed(1)+' / '+(e.total/1048576).toFixed(1)+' MB)'):'上传完成，Kindle 正在解压安装...';
    }
  };
  xhr.onload=()=>{
    btn.disabled=false;
    try{const j=JSON.parse(xhr.responseText);m.textContent=j.ok?'安装成功！已在 Kindle 生效':'失败：'+(j.err||'未知错误');}
    catch(e){m.textContent='响应异常';}
    refreshList();
  };
  xhr.onerror=()=>{btn.disabled=false;m.textContent='网络中断，请确认 Kindle 未休眠且在同一 Wi-Fi';};
  xhr.send(file);
}
async function importUrl(){
  const u=document.getElementById('u').value.trim();const m=document.getElementById('m2');const btn=document.getElementById('b2');
  if(!u){m.textContent='请输入 .zip 链接';return;}
  btn.disabled=true;m.textContent='Kindle 正在下载并解压（大词典请耐心等待）...';
  try{
    const r=await fetch('/import-url',{method:'POST',body:u});
    const j=await r.json();
    m.textContent=j.ok?'下载并安装成功！已在 Kindle 生效':'失败：'+(j.err||'下载失败');
  }catch(e){m.textContent='请求失败，请确认 Kindle 未休眠';}
  btn.disabled=false;refreshList();
}
refreshList();
</script></body></html>)HTML";

const char* kBgUploadHtml = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>微信读书 Kindle · Wi-Fi 传阅读背景图</title>
<style>
body{font-family:-apple-system,BlinkMacSystemFont,sans-serif;max-width:560px;margin:24px auto;padding:0 16px;background:#f6f7f9;color:#222}
h1{font-size:20px;margin:0 0 6px}
.sub{color:#666;font-size:13px;margin-bottom:18px}
.card{background:#fff;border-radius:12px;padding:16px;margin-bottom:14px;box-shadow:0 1px 4px rgba(0,0,0,.08)}
.card h2{font-size:15px;margin:0 0 10px}
input[type=file]{width:100%;box-sizing:border-box;padding:10px;border:1px solid #d0d5dd;border-radius:8px;font-size:14px;margin-bottom:10px}
button{width:100%;padding:11px;border:0;border-radius:8px;background:#111;color:#fff;font-size:15px;font-weight:600;cursor:pointer}
button:disabled{background:#999}
.bar{height:10px;background:#e5e7eb;border-radius:5px;overflow:hidden;margin:10px 0;display:none}
.bar>div{height:100%;width:0;background:#111;transition:width .15s}
.msg{font-size:13px;color:#333;white-space:pre-wrap;margin-top:6px}
</style></head><body>
<h1>微信读书 for Kindle · Wi-Fi 传背景图</h1>
<div class="sub">从手机相册或电脑选择任意 JPG / PNG 图片上传到 Kindle（较深图片会自动柔和提亮为淡雅阅读底纹）</div>
<div class="card">
  <h2>选择阅读背景图片（支持多选）</h2>
  <input id="f" type="file" accept="image/jpeg,image/png,image/bmp,.jpg,.jpeg,.png,.bmp" multiple>
  <button id="b1" onclick="uploadBgs()">上传到 Kindle</button>
  <div class="bar" id="bar"><div id="fill"></div></div>
  <div class="msg" id="m1"></div>
</div>
<script>
async function uploadBgs(){
  const inp=document.getElementById('f');const m=document.getElementById('m1');
  if(!inp.files.length){m.textContent='请先选择至少一张图片';return;}
  const btn=document.getElementById('b1');const bar=document.getElementById('bar');const fill=document.getElementById('fill');
  btn.disabled=true;bar.style.display='block';
  let okCnt=0;
  for(let i=0;i<inp.files.length;i++){
    const file=inp.files[i];
    fill.style.width='0%';
    m.textContent='正在上传 ('+(i+1)+'/'+inp.files.length+') '+file.name+' ...';
    await new Promise(resolve=>{
      const xhr=new XMLHttpRequest();
      xhr.open('POST','/upload-bg?name='+encodeURIComponent(file.name));
      xhr.upload.onprogress=e=>{if(e.lengthComputable)fill.style.width=Math.round(e.loaded*100/e.total)+'%';};
      xhr.onload=()=>{try{const j=JSON.parse(xhr.responseText);if(j.ok)okCnt++;else m.textContent='失败：'+(j.err||'未知错误');}catch(e){}resolve();};
      xhr.onerror=()=>{m.textContent='网络中断，请确认 Kindle 未休眠且在同一 Wi-Fi';resolve();};
      xhr.send(file);
    });
  }
  btn.disabled=false;
  m.textContent='上传完成！成功导入 '+okCnt+' 张背景图，点击 Kindle 右上角「停止并返回」即可选用。';
}
</script></body></html>)HTML";

} // namespace

DictWifiServer::DictWifiServer(DictService& dict, const AppConfig& cfg)
    : dict_(dict), cfg_(cfg) {}

DictWifiServer::~DictWifiServer() {
    stop();
}

std::string DictWifiServer::detect_lan_ip() {
    struct ifaddrs* ifaddr = nullptr;
    if (::getifaddrs(&ifaddr) != 0 || !ifaddr) return "127.0.0.1";
    std::string best;
    for (struct ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        char ip[INET_ADDRSTRLEN]{};
        auto* sin = reinterpret_cast<struct sockaddr_in*>(ifa->ifa_addr);
        if (!::inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
        std::string s(ip);
        if (s.rfind("127.", 0) == 0 || s.rfind("169.254.", 0) == 0) continue;
        if (ifa->ifa_name && (std::strncmp(ifa->ifa_name, "wlan", 4) == 0 ||
                              std::strncmp(ifa->ifa_name, "en", 2) == 0)) {
            best = s;
            break;
        }
        if (best.empty()) best = s;
    }
    ::freeifaddrs(ifaddr);
    return best.empty() ? "127.0.0.1" : best;
}

bool DictWifiServer::start(int preferred_port, bool bg_mode) {
    stop();
    stop_flag_.store(false);
    bg_mode_ = bg_mode;

    int fd = -1;
    int bound_port = 0;
    for (int p = preferred_port; p < preferred_port + 12; ++p) {
        fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        int yes = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        struct sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(static_cast<uint16_t>(p));
        if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0 &&
            ::listen(fd, 4) == 0) {
            bound_port = p;
            break;
        }
        ::close(fd);
        fd = -1;
    }
    if (fd < 0) {
        set_status_msg("启动失败：无法监听本地端口");
        return false;
    }

    listen_fd_ = fd;
#ifdef TARGET_KINDLE
    {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd),
                      "iptables -I INPUT -p tcp --dport %d -j ACCEPT >/dev/null 2>&1",
                      bound_port);
        int rc = std::system(cmd);
        (void)rc;
    }
#endif
    std::string ip = detect_lan_ip();
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.running = true;
        st_.port = bound_port;
        st_.url = "http://" + ip + ":" + std::to_string(bound_port);
        st_.message = "等待手机或电脑连接上传...";
        ++st_.revision;
    }
    worker_ = std::thread(&DictWifiServer::server_loop, this);
    log_info("DictWifiServer", "Started at " + st_.url);
    return true;
}

void DictWifiServer::stop() {
    stop_flag_.store(true);
    int prev_port = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        prev_port = st_.port;
    }
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
#ifdef TARGET_KINDLE
    if (prev_port > 0) {
        char cmd[128];
        std::snprintf(cmd, sizeof(cmd),
                      "iptables -D INPUT -p tcp --dport %d -j ACCEPT >/dev/null 2>&1",
                      prev_port);
        int rc = std::system(cmd);
        (void)rc;
    }
#else
    (void)prev_port;
#endif
    std::lock_guard<std::mutex> lk(mu_);
    st_.running = false;
    st_.port = 0;
    ++st_.revision;
}

DictWifiStatus DictWifiServer::status() const {
    std::lock_guard<std::mutex> lk(mu_);
    return st_;
}

void DictWifiServer::set_status_msg(const std::string& msg, bool bump_imported) {
    std::lock_guard<std::mutex> lk(mu_);
    st_.message = msg;
    if (bump_imported) ++st_.imported_count;
    ++st_.revision;
}

void DictWifiServer::server_loop() {
    while (!stop_flag_.load()) {
        struct pollfd pfd{};
        pfd.fd = listen_fd_;
        pfd.events = POLLIN;
        int rc = ::poll(&pfd, 1, 250);
        if (rc <= 0) continue;
        if (pfd.revents & POLLIN) {
            struct sockaddr_in cli{};
            socklen_t clen = sizeof(cli);
            int cfd = ::accept(listen_fd_, reinterpret_cast<struct sockaddr*>(&cli), &clen);
            if (cfd >= 0) {
                struct timeval tv{};
                tv.tv_sec = 30;
                ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                handle_client(cfd);
                ::close(cfd);
            }
        }
    }
}

void DictWifiServer::handle_client(int cfd) {
    std::string req;
    req.reserve(4096);
    char tmp[4096];
    size_t hdr_end = std::string::npos;
    while (req.size() < 32768) {
        ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
        if (n <= 0) return;
        req.append(tmp, static_cast<size_t>(n));
        hdr_end = req.find("\r\n\r\n");
        if (hdr_end != std::string::npos) break;
    }
    if (hdr_end == std::string::npos) {
        send_http(cfd, 400, "Bad Request", "text/plain", "Bad Request");
        return;
    }

    std::string header_part = req.substr(0, hdr_end);
    std::string body_prefix = req.substr(hdr_end + 4);

    size_t sp1 = header_part.find(' ');
    size_t sp2 = (sp1 != std::string::npos) ? header_part.find(' ', sp1 + 1) : std::string::npos;
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
        send_http(cfd, 400, "Bad Request", "text/plain", "Bad Request");
        return;
    }
    std::string method = header_part.substr(0, sp1);
    std::string target = header_part.substr(sp1 + 1, sp2 - sp1 - 1);

    int64_t content_len = 0;
    {
        std::string low = header_part;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        size_t clp = low.find("content-length:");
        if (clp != std::string::npos) {
            content_len = std::strtoll(header_part.c_str() + clp + 15, nullptr, 10);
        }
    }

    if (method == "GET" && (target == "/" || target.rfind("/?", 0) == 0)) {
        send_http(cfd, 200, "OK", "text/html; charset=utf-8", bg_mode_ ? kBgUploadHtml : kUploadHtml);
        return;
    }

    if (method == "POST" && target.rfind("/upload-bg", 0) == 0) {
        if (content_len <= 0 || content_len > 32LL * 1024 * 1024) {
            send_http(cfd, 400, "Bad Request", "application/json", "{\"ok\":false,\"err\":\"图片大小需在 32MB 以内\"}");
            return;
        }
        std::string raw_name = "custom_bg.jpg";
        size_t np = target.find("name=");
        if (np != std::string::npos) {
            size_t amp = target.find('&', np + 5);
            raw_name = url_decode(target.substr(np + 5, amp == std::string::npos ? std::string::npos : amp - (np + 5)));
        }
        // Keep extension (.jpg/.jpeg/.png/.bmp) and sanitize filename
        std::string ext = ".jpg";
        size_t dot = raw_name.rfind('.');
        if (dot != std::string::npos) {
            std::string e = raw_name.substr(dot);
            for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (e == ".jpg" || e == ".jpeg" || e == ".png" || e == ".bmp") ext = e;
        }
        std::string safe_base;
        std::string stem = (dot != std::string::npos) ? raw_name.substr(0, dot) : raw_name;
        for (unsigned char c : stem) {
            if (c >= 0x20 && c != '/' && c != '\\' && c != ':' && c != '*' &&
                c != '?' && c != '"' && c != '<' && c != '>' && c != '|') {
                safe_base.push_back(static_cast<char>(c));
            }
        }
        if (safe_base.empty()) safe_base = "bg_" + std::to_string(std::time(nullptr));
        if (safe_base.size() > 64) {
            size_t cut = 64;
            while (cut > 0 && (static_cast<unsigned char>(safe_base[cut]) & 0xC0) == 0x80) --cut;
            safe_base.resize(cut);
        }
        std::string bg_root = cfg_.data_dir + "/bg";
        ::mkdir(bg_root.c_str(), 0755);
        std::string out_path = bg_root + "/" + safe_base + ext;
        std::string tmp_path = out_path + ".tmp";

        FILE* fp = std::fopen(tmp_path.c_str(), "wb");
        if (!fp) {
            send_http(cfd, 500, "Internal Server Error", "application/json", "{\"ok\":false,\"err\":\"无法保存图片\"}");
            return;
        }
        int64_t received = 0;
        if (!body_prefix.empty()) {
            size_t w = std::min<size_t>(body_prefix.size(), static_cast<size_t>(content_len));
            std::fwrite(body_prefix.data(), 1, w, fp);
            received += static_cast<int64_t>(w);
        }
        std::vector<char> buf(65536);
        set_status_msg("正在接收背景图: " + safe_base + ext);
        while (received < content_len && !stop_flag_.load()) {
            size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(buf.size()), content_len - received));
            ssize_t n = ::recv(cfd, buf.data(), want, 0);
            if (n <= 0) break;
            if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), fp) != static_cast<size_t>(n)) {
                received = -1;
                break;
            }
            received += n;
        }
        std::fclose(fp);
        if (received != content_len) {
            std::remove(tmp_path.c_str());
            set_status_msg("图片上传中断，请重试");
            send_http(cfd, 400, "Bad Request", "application/json", "{\"ok\":false,\"err\":\"上传中断\"}");
            return;
        }
        std::remove(out_path.c_str());
        std::rename(tmp_path.c_str(), out_path.c_str());
        set_status_msg("已导入背景图: " + safe_base + ext, true);
        send_http(cfd, 200, "OK", "application/json", "{\"ok\":true}");
        return;
    }

    if (method == "GET" && target == "/status") {
        Json j = Json::object();
        Json arr = Json::array();
        for (const auto& name : dict_.local_dict_names()) arr.push_back(name);
        j["dicts"] = std::move(arr);
        j["status"] = status().message;
        send_http(cfd, 200, "OK", "application/json; charset=utf-8", j.dump());
        return;
    }

    if (method == "POST" && target.rfind("/upload", 0) == 0) {
        if (content_len <= 0 || content_len > 512LL * 1024 * 1024) {
            send_http(cfd, 400, "Bad Request", "application/json", "{\"ok\":false,\"err\":\"文件大小异常\"}");
            return;
        }
        std::string raw_name = "wifi_dict.zip";
        size_t np = target.find("name=");
        if (np != std::string::npos) {
            size_t amp = target.find('&', np + 5);
            raw_name = url_decode(target.substr(np + 5, amp == std::string::npos ? std::string::npos : amp - (np + 5)));
        }
        std::string dir_name = sanitize_dir_name(raw_name);
        std::string dict_root = cfg_.data_dir + "/dict";
        ::mkdir(dict_root.c_str(), 0755);
        std::string zip_path = dict_root + "/_wifi_upload.zip.tmp";

        FILE* fp = std::fopen(zip_path.c_str(), "wb");
        if (!fp) {
            send_http(cfd, 500, "Internal Server Error", "application/json", "{\"ok\":false,\"err\":\"无法创建临时文件\"}");
            return;
        }

        int64_t received = 0;
        if (!body_prefix.empty()) {
            size_t w = std::min<size_t>(body_prefix.size(), static_cast<size_t>(content_len));
            std::fwrite(body_prefix.data(), 1, w, fp);
            received += static_cast<int64_t>(w);
        }

        std::vector<char> buf(65536);
        int last_pct = -10;
        set_status_msg("正在接收: " + raw_name);
        while (received < content_len && !stop_flag_.load()) {
            size_t want = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(buf.size()), content_len - received));
            ssize_t n = ::recv(cfd, buf.data(), want, 0);
            if (n <= 0) break;
            if (std::fwrite(buf.data(), 1, static_cast<size_t>(n), fp) != static_cast<size_t>(n)) {
                received = -1;
                break;
            }
            received += n;
            int pct = static_cast<int>((received * 100) / content_len);
            if (pct - last_pct >= 10) {
                last_pct = pct;
                char mbuf[96];
                std::snprintf(mbuf, sizeof(mbuf), "正在接收 %s (%.1f / %.1f MB)",
                              dir_name.c_str(), received / 1048576.0, content_len / 1048576.0);
                set_status_msg(mbuf);
            }
        }
        std::fclose(fp);

        if (received != content_len) {
            std::remove(zip_path.c_str());
            set_status_msg("上传中断，请重试");
            send_http(cfd, 400, "Bad Request", "application/json", "{\"ok\":false,\"err\":\"上传中断\"}");
            return;
        }

        set_status_msg("接收完成，正在流式解压 " + dir_name + " ...");
        std::string err;
        bool ok = dict_.install_zip_file(zip_path, dir_name, &err);
        std::remove(zip_path.c_str());
        if (ok) {
            set_status_msg("已成功导入词典: " + dir_name, true);
            send_http(cfd, 200, "OK", "application/json", "{\"ok\":true}");
        } else {
            set_status_msg("解压失败: " + err);
            Json j = Json::object();
            j["ok"] = false;
            j["err"] = err;
            send_http(cfd, 400, "Bad Request", "application/json", j.dump());
        }
        return;
    }

    if (method == "POST" && target == "/import-url") {
        std::string url = body_prefix;
        while (static_cast<int64_t>(url.size()) < content_len && url.size() < 4096) {
            ssize_t n = ::recv(cfd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            url.append(tmp, static_cast<size_t>(n));
        }
        while (!url.empty() && (url.back() == '\r' || url.back() == '\n' || url.back() == ' ')) url.pop_back();
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            send_http(cfd, 400, "Bad Request", "application/json", "{\"ok\":false,\"err\":\"仅支持 http/https 直链\"}");
            return;
        }
        std::string dir_name = sanitize_dir_name(url);
        set_status_msg("正在拉取链接词典: " + dir_name);
        int last_pct = -10;
        std::string err;
        bool ok = dict_.install_zip_url(url, dir_name, [&](int64_t now_b, int64_t tot_b) {
            if (stop_flag_.load()) return false;
            if (tot_b > 0) {
                int pct = static_cast<int>((now_b * 100) / tot_b);
                if (pct - last_pct >= 10) {
                    last_pct = pct;
                    char mbuf[96];
                    std::snprintf(mbuf, sizeof(mbuf), "正在下载 %s (%d%%)", dir_name.c_str(), pct);
                    set_status_msg(mbuf);
                }
            }
            return true;
        }, &err);
        if (ok) {
            set_status_msg("已成功导入链接词典: " + dir_name, true);
            send_http(cfd, 200, "OK", "application/json", "{\"ok\":true}");
        } else {
            set_status_msg("拉取失败: " + err);
            Json j = Json::object();
            j["ok"] = false;
            j["err"] = err;
            send_http(cfd, 400, "Bad Request", "application/json", j.dump());
        }
        return;
    }

    send_http(cfd, 404, "Not Found", "text/plain", "Not Found");
}

} // namespace wr
