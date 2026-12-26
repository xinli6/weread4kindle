#include "weread/auth.hpp"
#include "weread/crypto.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include <cstdio>
#include <cstdlib>

namespace wr {

AuthService::AuthService(HttpClient& http, AppConfig& cfg)
    : http_(http), cfg_(cfg) {}

bool AuthService::restore_session() {
    // Prefer saved cookies.json first so renewed wr_skey tokens persist across restarts!
    if (http_.load_cookies(cfg_.cookies_file()) && is_logged_in()) {
        log_info("Auth", "Restored saved WeRead session cookies");
        return true;
    }
    if (!cfg_.cookie_override.empty()) {
        http_.import_cookie_header(cfg_.cookie_override);
        http_.save_cookies(cfg_.cookies_file());
        log_info("Auth", "Seeded session from config.json cookie_override");
        return is_logged_in();
    }
    return false;
}

bool AuthService::is_logged_in() const {
    return !http_.get_cookie("wr_skey").empty() ||
           !http_.get_cookie("wr_vid").empty() ||
           !http_.get_cookie("wr_rt").empty();
}

bool AuthService::renew_session() {
    auto r = http_.post_json("https://weread.qq.com/web/login/renewal", R"({"rq":"%2Fweb%2Fshelf"})");
    if (r.ok()) {
        http_.save_cookies(cfg_.cookies_file());
        log_info("Auth", "Session renewed successfully");
        return true;
    }
    return false;
}

void AuthService::logout() {
    http_.clear_cookies();
    std::remove(cfg_.cookies_file().c_str());
    std::remove((cfg_.data_dir + "/profile_cache.json").c_str());
    std::remove((cfg_.data_dir + "/bookshelf_cache.json").c_str());
    if (!cfg_.cookie_override.empty()) {
        cfg_.cookie_override.clear();
        cfg_.save();
    }
    log_info("Auth", "Logged out and cleared saved session cookies");
}

bool AuthService::start_qr_login(QrLoginSession& out, std::string* err) {
    // Prime initial cookies from homepage
    http_.get("https://weread.qq.com/");

    auto r = http_.post_json("https://weread.qq.com/web/login/getuid", "{}");
    if (!r.ok()) {
        if (err) *err = "Network error: " + (r.error.empty() ? std::to_string(r.status_code) : r.error);
        return false;
    }
    Json j;
    if (!Json::parse(r.body, j) || !j["uid"].is_string() || j["uid"].as_string().empty()) {
        if (err) *err = "Invalid getuid response";
        return false;
    }
    out.uid = j["uid"].as_string();
    out.qr_url = "https://weread.qq.com/web/confirm?pf=2&uid=" + out.uid;
    log_info("Auth", "QR login session created uid=" + out.uid);
    return true;
}

LoginPollState AuthService::poll_qr_login(const QrLoginSession& session, std::string* status_msg) {
    Json req = Json::object();
    req["uid"] = session.uid;
    auto r = http_.post_json("https://weread.qq.com/web/login/getinfo", req.dump());
    if (!r.ok()) {
        if (status_msg) *status_msg = "Polling retry...";
        return LoginPollState::Waiting;
    }
    Json j;
    if (!Json::parse(r.body, j) || !j.is_object()) {
        return LoginPollState::Waiting;
    }

    int errcode = j["errcode"].as_int(0);
    if (errcode == -2012 || errcode == -2010) {
        if (status_msg) *status_msg = "QR code expired";
        return LoginPollState::Expired;
    }

    if (j["skey"].is_string() && !j["skey"].as_string().empty()) {
        std::string skey = j["skey"].as_string();
        int64_t vid_num = j["vid"].is_number() ? j["vid"].as_int64() : std::strtoll(j["vid"].as_string().c_str(), nullptr, 10);
        std::string vid = (vid_num > 0) ? std::to_string(vid_num) : j["vid"].as_string();
        std::string code = j["code"].as_string();
        std::string rt = j["rt"].as_string();
        int pf = j["pf"].is_number() ? j["pf"].as_int(2) : 2;
        int is_auto_logout = j["isAutoLogout"].is_number() ? j["isAutoLogout"].as_int(0) : 0;

        // Generate a stable browser-like fingerprint for weblogin (required to receive refreshToken / wr_rt!)
        std::string fp = http_.get_cookie("wr_fp");
        if (fp.empty()) {
            std::string h = md5_hex("weread4kindle-fp-" + vid);
            // 10-digit numeric fingerprint matching WeRead web's generateFingerprint()
            uint32_t v = static_cast<uint32_t>(std::strtoul(h.substr(0, 8).c_str(), nullptr, 16));
            fp = std::to_string(v);
        }

        // Step 2: POST /web/login/weblogin with {vid, skey, code, fp, isAutoLogout, uid} -> returns accessToken + refreshToken
        Json wreq = Json::object();
        if (vid_num > 0) wreq["vid"] = vid_num;
        else wreq["vid"] = vid;
        wreq["skey"] = skey;
        if (!code.empty()) wreq["code"] = code;
        wreq["fp"] = fp;
        wreq["isAutoLogout"] = is_auto_logout;
        wreq["uid"] = session.uid;
        auto wr = http_.post_json("https://weread.qq.com/web/login/weblogin", wreq.dump());

        std::string access_token = skey;
        std::string refresh_token = rt;
        Json wj;
        if (wr.ok() && Json::parse(wr.body, wj) && wj.is_object()) {
            if (wj["accessToken"].is_string() && !wj["accessToken"].as_string().empty()) {
                access_token = wj["accessToken"].as_string();
            }
            if (wj["refreshToken"].is_string() && !wj["refreshToken"].as_string().empty()) {
                refresh_token = wj["refreshToken"].as_string();
            }
            if (wj["vid"].is_number() && wj["vid"].as_int64() > 0) {
                vid_num = wj["vid"].as_int64();
                vid = std::to_string(vid_num);
            }
            if (refresh_token.empty()) {
                std::string keys;
                for (const auto& kv : wj.as_object()) {
                    if (!keys.empty()) keys += ",";
                    keys += kv.first;
                }
                log_warn("Auth", "weblogin missing refreshToken; keys=[" + keys + "] err=" +
                         std::to_string(wj["errcode"].as_int(wj["errCode"].as_int(0))));
            }
        } else {
            log_warn("Auth", "weblogin response status=" + std::to_string(wr.status_code) +
                     " body=" + wr.body.substr(0, 160));
        }

        // Step 3: POST /web/login/session/init -> sets wr_vid, wr_skey, wr_rt, wr_pf, wr_ql cookies
        Json sreq = Json::object();
        if (vid_num > 0) sreq["vid"] = vid_num;
        else sreq["vid"] = vid;
        sreq["skey"] = access_token;
        if (!refresh_token.empty()) sreq["rt"] = refresh_token;
        sreq["pf"] = pf;
        sreq["ql"] = false;
        http_.post_json("https://weread.qq.com/web/login/session/init", sreq.dump());

        if (!access_token.empty())  http_.set_cookie("wr_skey", access_token);
        if (!vid.empty())           http_.set_cookie("wr_vid", vid);
        if (!refresh_token.empty()) http_.set_cookie("wr_rt", refresh_token);
        if (!fp.empty())            http_.set_cookie("wr_fp", fp);
        http_.set_cookie("wr_pf", std::to_string(pf));
        http_.save_cookies(cfg_.cookies_file());

        bool has_rt = !http_.get_cookie("wr_rt").empty();
        if (status_msg) *status_msg = "Login confirmed!";
        log_info("Auth", "WeRead login succeeded vid=" + vid + " has_rt=" + (has_rt ? "1" : "0"));
        return LoginPollState::Confirmed;
    }

    if (j["code"].is_string() && !j["code"].as_string().empty()) {
        if (status_msg) *status_msg = "Scanned - confirm on phone";
        return LoginPollState::Scanned;
    }
    return LoginPollState::Waiting;
}

} // namespace wr
