#include "weread/http_client.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace wr {

namespace {

size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

struct HeaderCtx {
    std::vector<std::string> set_cookies;
};

size_t header_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t total = size * nmemb;
    std::string line(ptr, total);
    auto* ctx = static_cast<HeaderCtx*>(userdata);
    if (line.size() > 11) {
        std::string prefix = line.substr(0, 11);
        for (char& c : prefix) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (prefix == "set-cookie:") {
            ctx->set_cookies.push_back(line.substr(11));
        }
    }
    return total;
}

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::string find_ca_bundle() {
    static std::string cached;
    if (!cached.empty()) return cached;
    const char* candidates[] = {
        std::getenv("CURL_CA_BUNDLE"),
        std::getenv("SSL_CERT_FILE"),
        "/mnt/us/extensions/weread4kindle/data/cacert.pem",
        "/mnt/us/weread4kindle/cacert.pem",
        "kual/weread4kindle/data/cacert.pem",
        "/etc/ssl/certs/ca-certificates.crt"
    };
    for (const char* p : candidates) {
        if (!p || !*p) continue;
        struct stat st{};
        if (::stat(p, &st) == 0 && st.st_size > 0) {
            cached = p;
            return cached;
        }
    }
    return "";
}

} // namespace

HttpClient::HttpClient() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

HttpClient::~HttpClient() = default;

bool HttpClient::load_cookies(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_object()) return false;
    std::lock_guard<std::mutex> lk(cookie_mu_);
    cookies_.clear();
    for (const auto& kv : j.as_object()) {
        if (kv.second.is_string()) cookies_[kv.first] = kv.second.as_string();
    }
    return !cookies_.empty();
}

bool HttpClient::save_cookies(const std::string& path) const {
    Json j = Json::object();
    {
        std::lock_guard<std::mutex> lk(cookie_mu_);
        for (const auto& kv : cookies_) j[kv.first] = kv.second;
    }
    std::ofstream ofs(path);
    if (!ofs.is_open()) return false;
    ofs << j.dump(2) << "\n";
    return true;
}

void HttpClient::set_cookie(const std::string& name, const std::string& value) {
    std::lock_guard<std::mutex> lk(cookie_mu_);
    if (!name.empty()) cookies_[name] = value;
}

void HttpClient::import_cookie_header(const std::string& cookie_header) {
    std::lock_guard<std::mutex> lk(cookie_mu_);
    size_t pos = 0;
    while (pos < cookie_header.size()) {
        size_t semi = cookie_header.find(';', pos);
        std::string part = (semi == std::string::npos)
            ? cookie_header.substr(pos)
            : cookie_header.substr(pos, semi - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) {
            std::string k = trim(part.substr(0, eq));
            std::string v = trim(part.substr(eq + 1));
            if (!k.empty()) cookies_[k] = v;
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
}

std::string HttpClient::get_cookie(const std::string& name) const {
    std::lock_guard<std::mutex> lk(cookie_mu_);
    auto it = cookies_.find(name);
    return it != cookies_.end() ? it->second : "";
}

void HttpClient::clear_cookies() {
    std::lock_guard<std::mutex> lk(cookie_mu_);
    cookies_.clear();
}

std::string HttpClient::build_cookie_header() const {
    std::lock_guard<std::mutex> lk(cookie_mu_);
    std::string out;
    bool first = true;
    for (const auto& kv : cookies_) {
        if (!first) out += "; ";
        first = false;
        out += kv.first + "=" + kv.second;
    }
    return out;
}

void HttpClient::parse_set_cookie(const std::string& header_line) {
    size_t semi = header_line.find(';');
    std::string kv = trim(semi == std::string::npos ? header_line : header_line.substr(0, semi));
    size_t eq = kv.find('=');
    if (eq != std::string::npos) {
        std::string k = trim(kv.substr(0, eq));
        std::string v = trim(kv.substr(eq + 1));
        if (!k.empty()) {
            // Never let a transient server error / Max-Age=0 wipe saved WeRead auth cookies
            if ((v.empty() || v == "deleted") &&
                (k == "wr_skey" || k == "wr_vid" || k == "wr_rt" ||
                 k == "wr_gid" || k == "wr_fp" || k == "wr_ql" || k == "wr_pf")) {
                return;
            }
            std::lock_guard<std::mutex> lk(cookie_mu_);
            cookies_[k] = v;
        }
    }
}

HttpResponse HttpClient::get(const std::string& url, const std::map<std::string, std::string>& extra_headers) {
    return request("GET", url, "", extra_headers);
}

HttpResponse HttpClient::post_json(const std::string& url, const std::string& json_body,
                                   const std::map<std::string, std::string>& extra_headers) {
    return request("POST", url, json_body, extra_headers);
}

bool HttpClient::has_network_route() {
#ifdef TARGET_KINDLE
    std::ifstream ifs("/proc/net/route");
    if (!ifs.is_open()) return true;
    std::string line;
    std::getline(ifs, line); // header
    while (std::getline(ifs, line)) {
        std::istringstream iss(line);
        std::string iface, dest, gw;
        unsigned int flags = 0;
        if (iss >> iface >> dest >> gw >> std::hex >> flags) {
            // Default IPv4 route (00000000) with RTF_UP (0x1) on a non-loopback interface
            if (iface != "lo" && dest == "00000000" && (flags & 0x1u)) {
                return true;
            }
        }
    }
    return false;
#else
    return true;
#endif
}

HttpResponse HttpClient::request(const std::string& method, const std::string& url,
                                 const std::string& body, const std::map<std::string, std::string>& extra_headers) {
    HttpResponse resp;
    if (!has_network_route()) {
        resp.error = "offline (no network route)";
        return resp;
    }
    // Thread-local persistent CURL* handle keeps TCP + mbedTLS sessions alive across requests!
    // Cuts per-request latency on Kindle Voyage ARMv7 from ~1200ms down to ~80ms.
    struct ThreadCurl {
        CURL* h = nullptr;
        ~ThreadCurl() { if (h) curl_easy_cleanup(h); }
    };
    static thread_local ThreadCurl tl_curl;
    if (!tl_curl.h) tl_curl.h = curl_easy_init();
    CURL* curl = tl_curl.h;
    if (!curl) {
        resp.error = "curl_easy_init failed";
        return resp;
    }
    curl_easy_reset(curl);

    HeaderCtx hctx;
    struct curl_slist* headers = nullptr;
    bool is_weread = (url.find("weread.qq.com") != std::string::npos);
    if (!extra_headers.count("User-Agent")) {
        headers = curl_slist_append(headers, "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    }
    if (!extra_headers.count("Accept")) {
        headers = curl_slist_append(headers, "Accept: application/json, text/plain, */*");
    }
    if (is_weread && !extra_headers.count("Origin")) {
        headers = curl_slist_append(headers, "Origin: https://weread.qq.com");
    }
    if (is_weread && !extra_headers.count("Referer")) {
        headers = curl_slist_append(headers, "Referer: https://weread.qq.com/");
    }
    if (method == "POST") {
        headers = curl_slist_append(headers, "Content-Type: application/json;charset=UTF-8");
    }
    if (is_weread) {
        std::string cookie_hdr = build_cookie_header();
        if (!cookie_hdr.empty()) {
            std::string line = "Cookie: " + cookie_hdr;
            headers = curl_slist_append(headers, line.c_str());
        }
    }
    for (const auto& kv : extra_headers) {
        std::string line = kv.first + ": " + kv.second;
        headers = curl_slist_append(headers, line.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    std::string ca = find_ca_bundle();
    if (!ca.empty()) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, ca.c_str());
    }

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    }

    CURLcode rc = curl_easy_perform(curl);
    // If a reused keep-alive connection was closed by the server/Wi-Fi sleep, retry once on a fresh socket
    if (rc == CURLE_GOT_NOTHING || rc == CURLE_RECV_ERROR || rc == CURLE_SEND_ERROR) {
        resp.body.clear();
        hctx.set_cookies.clear();
        curl_easy_setopt(curl, CURLOPT_FRESH_CONNECT, 1L);
        rc = curl_easy_perform(curl);
    }
    if (rc != CURLE_OK) {
        resp.error = curl_easy_strerror(rc);
        log_warn("HttpClient", method + " " + url + " failed: " + resp.error);
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status_code);
        for (const auto& sc : hctx.set_cookies) parse_set_cookie(sc);
    }

    curl_slist_free_all(headers);
    return resp;
}

bool HttpClient::download_file(const std::string& url, const std::string& dest_path,
                               const ProgressCb& progress_cb, std::string* err,
                               const std::map<std::string, std::string>& extra_headers) {
    if (!has_network_route()) {
        if (err) *err = "offline (no network route)";
        return false;
    }

    // Start clean before first attempt; subsequent retry attempts resume from existing partial bytes!
    std::remove(dest_path.c_str());

    // Only request transparent gzip on non-archive text/json endpoints; binary .zip/.ttf files
    // shouldn't be gzipped so byte-range HTTP 206 resume works cleanly across disconnects.
    bool is_text_endpoint = (url.size() > 5 && url.compare(url.size() - 5, 5, ".json") == 0);

    const int kMaxAttempts = 4;
    CURLcode last_rc = CURLE_OK;
    long last_status = 0;

    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        int64_t resume_from = 0;
        if (!is_text_endpoint && attempt > 0) {
            struct stat st{};
            if (::stat(dest_path.c_str(), &st) == 0 && st.st_size > 0) {
                resume_from = static_cast<int64_t>(st.st_size);
            }
        }

        FILE* fp = std::fopen(dest_path.c_str(), resume_from > 0 ? "r+b" : "wb");
        if (!fp) {
            if (err) *err = "Cannot open file for writing: " + dest_path;
            return false;
        }
        if (resume_from > 0) {
            std::fseek(fp, 0, SEEK_END);
        }

        CURL* curl = curl_easy_init();
        if (!curl) {
            std::fclose(fp);
            if (err) *err = "curl_easy_init failed";
            return false;
        }

        struct DlState {
            FILE* fp;
            int64_t base_bytes;
            bool truncated_for_200;
            const ProgressCb* cb;
        };
        DlState state{fp, resume_from, false, &progress_cb};

        auto hdr_cb = [](char* buf, size_t size, size_t nitems, void* userdata) -> size_t {
            size_t total = size * nitems;
            auto* st = static_cast<DlState*>(userdata);
            if (st && st->base_bytes > 0 && !st->truncated_for_200 && total > 12 &&
                std::strncmp(buf, "HTTP/", 5) == 0) {
                const char* sp = std::strchr(buf, ' ');
                if (sp) {
                    int code = std::atoi(sp + 1);
                    if (code == 200) {
                        // Server ignored Range and is sending the full file from byte 0 -> rewind & truncate!
                        std::fflush(st->fp);
                        std::rewind(st->fp);
                        if (::ftruncate(fileno(st->fp), 0) == 0) {
                            st->base_bytes = 0;
                            st->truncated_for_200 = true;
                        }
                    }
                }
            }
            return total;
        };

        auto file_write_cb = [](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
            auto* st = static_cast<DlState*>(userdata);
            return std::fwrite(ptr, size, nmemb, st->fp);
        };

        auto xfer_cb = [](void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
            auto* st = static_cast<DlState*>(clientp);
            if (st && st->cb && *(st->cb)) {
                int64_t cur = st->base_bytes + static_cast<int64_t>(dlnow);
                int64_t tot = (dltotal > 0) ? (st->base_bytes + static_cast<int64_t>(dltotal)) : 0;
                if (!(*(st->cb))(cur, tot)) {
                    return 1; // abort transfer
                }
            }
            return 0;
        };

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "weread4kindle");
        struct curl_slist* dl_headers = nullptr;
        for (const auto& kv : extra_headers) {
            std::string line = kv.first + ": " + kv.second;
            dl_headers = curl_slist_append(dl_headers, line.c_str());
        }
        if (dl_headers) {
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, dl_headers);
        }
        if (resume_from > 0) {
            curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(resume_from));
            curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION,
                             static_cast<size_t(*)(char*, size_t, size_t, void*)>(hdr_cb));
            curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
        }
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,
                         static_cast<size_t(*)(char*, size_t, size_t, void*)>(file_write_cb));
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        if (is_text_endpoint) {
            curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
        }
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 900L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        std::string ca = find_ca_bundle();
        if (!ca.empty()) {
            curl_easy_setopt(curl, CURLOPT_CAINFO, ca.c_str());
        }
        if (progress_cb) {
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                             static_cast<int(*)(void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t)>(xfer_cb));
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);
        }

        last_rc = curl_easy_perform(curl);
        last_status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &last_status);
        if (dl_headers) curl_slist_free_all(dl_headers);
        curl_easy_cleanup(curl);
        std::fclose(fp);

        if (last_rc == CURLE_OK && (last_status == 200 || last_status == 206 || last_status == 416)) {
            return true;
        }
        if (last_rc == CURLE_ABORTED_BY_CALLBACK) {
            break; // User cancelled
        }
        // Fatal 4xx client error (401/403/404) -> do not waste time retrying same URL
        if (last_rc == CURLE_OK && last_status >= 400 && last_status < 500 && last_status != 429) {
            break;
        }
        if (attempt + 1 < kMaxAttempts) {
            log_warn("HttpClient", "Download interrupted (" +
                     std::string(last_rc != CURLE_OK ? curl_easy_strerror(last_rc) : ("HTTP " + std::to_string(last_status))) +
                     "), retrying with resume (" + std::to_string(attempt + 2) + "/" + std::to_string(kMaxAttempts) + ")");
            ::usleep(1800000);
        }
    }

    std::remove(dest_path.c_str());
    if (err) {
        *err = (last_rc != CURLE_OK) ? curl_easy_strerror(last_rc) : ("HTTP " + std::to_string(last_status));
    }
    return false;
}

} // namespace wr
