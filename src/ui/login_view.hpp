#pragma once
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/qrcode.hpp"
#include "weread/auth.hpp"
#include <cstdint>
#include <string>

namespace wr {

enum class LoginResult {
    Ongoing,
    Success,
    Quit
};

class LoginView {
public:
    LoginView(AuthService& auth, FontEngine& font);

    void enter();
    LoginResult handle_event(const InputEvent& ev);
    LoginResult tick(int64_t now_sec);
    void render(Canvas& canvas, Display& display, bool full_refresh);

private:
    void start_new_qr();

    AuthService& auth_;
    FontEngine& font_;
    QrLoginSession session_;
    QrCode qr_;
    bool has_qr_ = false;
    std::string status_text_ = "正在获取登录二维码...";
    int64_t last_poll_sec_ = 0;
    int view_w_ = 1072;
    int view_h_ = 1448;
    bool dirty_ = true;
};

} // namespace wr
