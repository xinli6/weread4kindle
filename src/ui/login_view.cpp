#include "ui/login_view.hpp"
#include <ctime>

namespace wr {

LoginView::LoginView(AuthService& auth, FontEngine& font)
    : auth_(auth), font_(font) {}

void LoginView::enter() {
    start_new_qr();
}

void LoginView::start_new_qr() {
    has_qr_ = false;
    std::string err;
    if (auth_.start_qr_login(session_, &err)) {
        has_qr_ = QrCode::encode_text(session_.qr_url, qr_);
        status_text_ = has_qr_ ? "请使用手机微信扫一扫登录" : "二维码生成失败";
    } else {
        status_text_ = "获取二维码失败: " + err;
    }
    last_poll_sec_ = static_cast<int64_t>(std::time(nullptr));
    dirty_ = true;
}

LoginResult LoginView::handle_event(const InputEvent& ev) {
    if (ev.type == EventType::Quit) return LoginResult::Quit;
    if (ev.type == EventType::Tap) {
        // Bottom-left: Refresh QR; Bottom-right: Quit
        if (ev.y > view_h_ - 240) {
            if (ev.x < view_w_ / 2) {
                start_new_qr();
            } else {
                return LoginResult::Quit;
            }
        }
    }
    return LoginResult::Ongoing;
}

LoginResult LoginView::tick(int64_t now_sec) {
    if (!has_qr_) return LoginResult::Ongoing;
    if (now_sec - last_poll_sec_ < 2) return LoginResult::Ongoing;
    last_poll_sec_ = now_sec;

    std::string msg;
    LoginPollState st = auth_.poll_qr_login(session_, &msg);
    if (st == LoginPollState::Confirmed) {
        status_text_ = "登录成功，正在进入书架...";
        dirty_ = true;
        return LoginResult::Success;
    } else if (st == LoginPollState::Scanned) {
        if (status_text_ != "已扫码，请在手机上确认登录") {
            status_text_ = "已扫码，请在手机上确认登录";
            dirty_ = true;
        }
    } else if (st == LoginPollState::Expired) {
        status_text_ = "二维码已过期，点击左下角刷新";
        has_qr_ = false;
        dirty_ = true;
    }
    return LoginResult::Ongoing;
}

void LoginView::render(Canvas& canvas, Display& display, bool full_refresh) {
    if (!dirty_ && !full_refresh) return;
    dirty_ = false;

    const int W = canvas.width();
    const int H = canvas.height();
    view_w_ = W;
    view_h_ = H;
    canvas.clear(255);

    // Title (official E-Ink minimalist style)
    std::string title = "微信读书";
    int tw = font_.measure_width(title, 52);
    font_.draw_text(canvas, (W - tw) / 2, 170, title, 52, 0);
    std::string sub = "墨水屏版 · Kindle";
    int subw = font_.measure_width(sub, 24);
    font_.draw_text(canvas, (W - subw) / 2, 218, sub, 24, 110);

    // QR Code box
    if (has_qr_) {
        canvas.stroke_rect((W - 520) / 2, 290, 520, 520, 2, 60);
        qr_.draw(canvas, W / 2, 550, 480);
    } else {
        canvas.stroke_rect((W - 520) / 2, 290, 520, 520, 2, 150);
        std::string ph = "正在加载二维码...";
        int pw = font_.measure_width(ph, 28);
        font_.draw_text(canvas, (W - pw) / 2, 560, ph, 28, 90);
    }

    // Status message
    int sw = font_.measure_width(status_text_, 32);
    font_.draw_text(canvas, (W - sw) / 2, 900, status_text_, 32, 0);

    // Cookie fallback hint
    std::string hint = "提示: 也可在 config.json 中填写 cookie_override 免扫码登录";
    int hw = font_.measure_width(hint, 24);
    font_.draw_text(canvas, (W - hw) / 2, 980, hint, 24, 100);

    // Bottom buttons
    canvas.stroke_rect(100, H - 180, 380, 90, 2, 0);
    std::string btn_ref = "刷新二维码";
    font_.draw_text(canvas, 100 + (380 - font_.measure_width(btn_ref, 30)) / 2, H - 124, btn_ref, 30, 0);

    canvas.stroke_rect(W - 480, H - 180, 380, 90, 2, 0);
    std::string btn_quit = "退出";
    font_.draw_text(canvas, (W - 480) + (380 - font_.measure_width(btn_quit, 30)) / 2, H - 124, btn_quit, 30, 0);

    display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
}

} // namespace wr
