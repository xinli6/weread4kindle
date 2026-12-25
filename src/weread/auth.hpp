#pragma once
#include "core/config.hpp"
#include "weread/http_client.hpp"
#include <string>

namespace wr {

enum class LoginPollState {
    Waiting,
    Scanned,
    Confirmed,
    Expired,
    Error
};

struct QrLoginSession {
    std::string uid;
    std::string qr_url;
};

class AuthService {
public:
    AuthService(HttpClient& http, const AppConfig& cfg);

    bool restore_session();
    bool is_logged_in() const;
    bool renew_session();

    bool start_qr_login(QrLoginSession& out, std::string* err = nullptr);
    LoginPollState poll_qr_login(const QrLoginSession& session, std::string* status_msg = nullptr);

private:
    HttpClient& http_;
    const AppConfig& cfg_;
};

} // namespace wr
