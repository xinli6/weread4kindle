#include "weread/auth.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include <cstdio>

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
    return !http_.get_cookie("wr_skey").empty() || !http_.get_cookie("wr_vid").empty();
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
        std::string vid = j["vid"].is_number() ? std::to_string(j["vid"].as_int64()) : j["vid"].as_string();
        std::string rt = j["rt"].as_string();

        // Finalize web login session
        Json wreq = Json::object();
        wreq["uid"] = session.uid;
        wreq["vid"] = vid;
        wreq["skey"] = skey;
        if (!rt.empty()) wreq["rt"] = rt;
        http_.post_json("https://weread.qq.com/web/login/weblogin", wreq.dump());

        if (!skey.empty()) http_.set_cookie("wr_skey", skey);
        if (!vid.empty())  http_.set_cookie("wr_vid", vid);
        if (!rt.empty())   http_.set_cookie("wr_rt", rt);
        http_.save_cookies(cfg_.cookies_file());

        if (status_msg) *status_msg = "Login confirmed!";
        log_info("Auth", "WeRead login succeeded vid=" + vid);
        return LoginPollState::Confirmed;
    }

    if (j["code"].is_string() && !j["code"].as_string().empty()) {
        if (status_msg) *status_msg = "Scanned - confirm on phone";
        return LoginPollState::Scanned;
    }
    return LoginPollState::Waiting;
}

} // namespace wr
