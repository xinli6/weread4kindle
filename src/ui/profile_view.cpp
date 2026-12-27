#include "ui/profile_view.hpp"
#include "core/config.hpp"
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace wr {

ProfileView::ProfileView(WeReadApi& api, SyncService& sync, FontEngine& font)
    : api_(api), sync_(sync), font_(font) {}

void ProfileView::enter(const std::vector<BookItem>& shelf_books) {
    confirm_logout_ = false;
    dirty_ = true;

    // Refresh reading statistics from bookshelf
    total_books_ = static_cast<int>(shelf_books.size());
    finished_books_ = 0;
    reading_books_ = 0;
    offline_books_ = 0;
    for (const auto& b : shelf_books) {
        if (b.progress_pct >= 100) ++finished_books_;
        else if (b.progress_pct > 0) ++reading_books_;
        if (api_.is_book_offline(b.book_id)) ++offline_books_;
    }

    // Fetch user profile (nickname, avatar, location, medal)
    api_.fetch_user_profile(profile_);

    if (!profile_.avatar_url.empty() && (!has_avatar_ || cached_avatar_vid_ != profile_.user_vid)) {
        std::string avatar_path;
        if (api_.fetch_avatar(profile_.user_vid, profile_.avatar_url, avatar_path) &&
            load_eink_image(avatar_path, 180, 180, avatar_img_, ImageFitMode::Cover)) {
            has_avatar_ = true;
            cached_avatar_vid_ = profile_.user_vid;
        }
    }
}

ProfileAction ProfileView::handle_event(const InputEvent& ev) {
    if (ev.type == EventType::Quit) return ProfileAction::Quit;

    if (ev.type == EventType::SwipeRight || ev.type == EventType::PrevPage) {
        if (confirm_logout_) {
            confirm_logout_ = false;
            dirty_ = true;
            return ProfileAction::None;
        }
        return ProfileAction::BackToShelf;
    }

    if (ev.type == EventType::Tap) {
        if (ev.y < 114) {
            if (ev.x < 260) return ProfileAction::BackToShelf;
            return ProfileAction::None;
        }

        const int W = view_w_;
        const int H = view_h_;
        if (confirm_logout_) {
            if (ev.y >= H - 290 && ev.y <= H - 140) {
                if (ev.x < W / 2) {
                    confirm_logout_ = false;
                    dirty_ = true;
                    return ProfileAction::None;
                } else {
                    has_avatar_ = false;
                    cached_avatar_vid_.clear();
                    confirm_logout_ = false;
                    return ProfileAction::Logout;
                }
            }
            confirm_logout_ = false;
            dirty_ = true;
            return ProfileAction::None;
        }

        // [检查更新] / [立即更新到 vX.Y.Z] button (y: H - 418 .. H - 322)
        if (ev.y >= H - 424 && ev.y <= H - 318 && ev.x >= 120 && ev.x <= W - 120) {
            if (update_installed_) {
                return ProfileAction::Quit;
            }
            if (update_checked_ && update_info_.has_update) {
                std::string err;
                update_status_ = "正在下载更新 " + update_info_.tag_name + "...";
                if (api_.install_app_update(update_info_, nullptr, &err)) {
                    update_installed_ = true;
                    update_status_ = "已更新至 " + update_info_.tag_name + "！点击下方按钮退出重进生效";
                } else {
                    update_status_ = err.empty() ? "下载安装失败，请重试" : err;
                }
            } else {
                std::string err;
                if (api_.check_app_update(kAppVersion, update_info_, &err)) {
                    update_checked_ = true;
                    if (update_info_.has_update) {
                        char sbuf[32];
                        std::snprintf(sbuf, sizeof(sbuf), "%.1f MB",
                                      static_cast<double>(update_info_.size_bytes) / (1024.0 * 1024.0));
                        update_status_ = "发现新版本 " + update_info_.tag_name + " (" + std::string(sbuf) + ")";
                    } else {
                        update_status_ = "已是最新版本 (" + std::string(kAppVersion) + ")";
                    }
                } else {
                    update_status_ = err.empty() ? "检查更新失败" : err;
                }
            }
            dirty_ = true;
            return ProfileAction::None;
        }

        if (ev.y >= H - 310 && ev.y <= H - 160 && ev.x >= 120 && ev.x <= W - 120) {
            confirm_logout_ = true;
            dirty_ = true;
            return ProfileAction::None;
        }
    }
    return ProfileAction::None;
}

void ProfileView::render(Canvas& canvas, Display& display, bool full_refresh) {
    if (!dirty_ && !full_refresh) return;
    dirty_ = false;

    const int W = canvas.width();
    const int H = canvas.height();
    view_w_ = W;
    view_h_ = H;
    canvas.clear(255);

    // Top bar
    font_.draw_text(canvas, 44, 74, "‹ 书架", 36, 0);
    int tw = font_.measure_width("我的", 40, true);
    font_.draw_text(canvas, (W - tw) / 2, 76, "我的", 40, 0, true);

    std::time_t now = std::time(nullptr);
    std::tm tmb{};
    localtime_r(&now, &tmb);
    char tbuf[16];
    std::strftime(tbuf, sizeof(tbuf), "%H:%M", &tmb);
    std::string sys_info(tbuf);
    int bat = display.get_battery_percent();
    if (bat >= 0) sys_info += " " + std::to_string(bat) + "%";
    int sw = font_.measure_width(sys_info, 26);
    font_.draw_text(canvas, W - 48 - sw, 74, sys_info, 26, 40);

    canvas.fill_rect(0, 112, W, 3, 0);

    // ---- Account Card (y: 156..384) ----
    const int ax = 64, ay = 166, asize = 180;
    canvas.fill_rect(ax + 5, ay + 5, asize, asize, 210);
    canvas.fill_rect(ax, ay, asize, asize, 240);
    if (has_avatar_) {
        canvas.blit_gray(ax, ay, avatar_img_.width, avatar_img_.height, avatar_img_.pixels.data());
    } else {
        std::string init = !profile_.name.empty() ? profile_.name.substr(0, 1) : "我";
        int iw = font_.measure_width(init, 68, true);
        font_.draw_text(canvas, ax + (asize - iw) / 2, ay + 114, init, 68, 0, true);
    }
    canvas.stroke_rect(ax, ay, asize, asize, 3, 0);

    int tx = ax + asize + 44;
    std::string display_name = !profile_.name.empty() ? profile_.name : "微信读书用户";
    font_.draw_text_clipped(canvas, tx, ay + 58, W - tx - 56, display_name, 46, 0, true);

    // Membership badge pill right below nickname
    if (!profile_.member_label.empty()) {
        int mw = font_.measure_width(profile_.member_label, 24, true);
        int pill_w = mw + 28;
        int pill_h = 40;
        int py = ay + 78;
        if (profile_.is_paying_member || profile_.is_trial_member) {
            canvas.fill_rect(tx, py, pill_w, pill_h, 0);
            font_.draw_text(canvas, tx + 14, py + 29, profile_.member_label, 24, 255, true);
        } else {
            canvas.stroke_rect(tx, py, pill_w, pill_h, 2, 80);
            font_.draw_text(canvas, tx + 14, py + 29, profile_.member_label, 24, 60, false);
        }
    }

    std::string id_line = "账号 ID: " + (!profile_.user_vid.empty() ? profile_.user_vid : "未获取");
    if (!profile_.location.empty()) id_line += "  ·  " + profile_.location;
    font_.draw_text_clipped(canvas, tx, ay + 158, W - tx - 56, id_line, 26, 50);

    canvas.draw_hline(56, 396, W - 112, 160);

    // ---- Reading Stats Section (y: 446..980) ----
    font_.draw_text(canvas, 64, 462, "阅读统计", 36, 0, true);

    const int card_gap = 36;
    const int card_w = (W - 128 - card_gap) / 2;
    const int card_h = 176;
    struct StatItem { std::string val; std::string label; };
    StatItem stats[4] = {
        {std::to_string(total_books_) + " 本",    "书架藏书"},
        {std::to_string(finished_books_) + " 本", "已读完"},
        {std::to_string(reading_books_) + " 本",  "正在阅读"},
        {std::to_string(offline_books_) + " 本",  "已离线下载"}
    };

    for (int i = 0; i < 4; ++i) {
        int r = i / 2;
        int c = i % 2;
        int cx = 64 + c * (card_w + card_gap);
        int cy = 498 + r * (card_h + 28);
        canvas.stroke_rect(cx, cy, card_w, card_h, 2, 0);

        int vw = font_.measure_width(stats[i].val, 46, true);
        font_.draw_text(canvas, cx + (card_w - vw) / 2, cy + 86, stats[i].val, 46, 0, true);

        int lw = font_.measure_width(stats[i].label, 28);
        font_.draw_text(canvas, cx + (card_w - lw) / 2, cy + 140, stats[i].label, 28, 50);
    }

    // Current session reading time summary bar
    int sess_min = sync_.total_session_seconds() / 60;
    std::string sess_txt = "本次阅读时长：" + std::to_string(sess_min) + " 分钟";
    canvas.stroke_rect(64, 910, W - 128, 92, 2, 120);
    font_.draw_text(canvas, 96, 968, sess_txt, 30, 0);

    std::string hint = "更多阅读数据统计持续完善中";
    int hw = font_.measure_width(hint, 24);
    font_.draw_text(canvas, (W - hw) / 2, 1054, hint, 24, 90);

    // ---- OTA Online Update & Account Action Section (anchored from bottom H) ----
    if (!confirm_logout_) {
        if (!update_status_.empty()) {
            int usw = font_.measure_width(update_status_, 26);
            font_.draw_text_clipped(canvas, std::max(48, (W - usw) / 2), H - 442, W - 96, update_status_, 26, 40);
        }

        int ubx = 140, uby = H - 418, ubw = W - 280, ubh = 92;
        bool highlight_upd = (update_checked_ && update_info_.has_update) || update_installed_;
        std::string ulbl = update_installed_
            ? "更新完成 · 点击退出应用"
            : ((update_checked_ && update_info_.has_update)
                   ? ("立即无线更新到 " + update_info_.tag_name)
                   : "检查在线更新");
        if (highlight_upd) {
            canvas.fill_rect(ubx, uby, ubw, ubh, 0);
            int ulw = font_.measure_width(ulbl, 32, true);
            font_.draw_text(canvas, ubx + (ubw - ulw) / 2, uby + 58, ulbl, 32, 255, true);
        } else {
            canvas.stroke_rect(ubx, uby, ubw, ubh, 2, 0);
            int ulw = font_.measure_width(ulbl, 32, true);
            font_.draw_text(canvas, ubx + (ubw - ulw) / 2, uby + 58, ulbl, 32, 0, true);
        }

        int bx = 140, by = H - 292, bw = W - 280, bh = 96;
        canvas.stroke_rect(bx, by, bw, bh, 3, 0);
        std::string lbl = "退出登录 / 切换账号";
        int lw = font_.measure_width(lbl, 34, true);
        font_.draw_text(canvas, bx + (bw - lw) / 2, by + 62, lbl, 34, 0, true);
    } else {
        std::string q = "确认退出当前账号并重新扫码登录？";
        int qw = font_.measure_width(q, 30);
        font_.draw_text(canvas, (W - qw) / 2, H - 302, q, 30, 0);

        int btn_w = std::min(380, (W - 280) / 2);
        int c_x = 120, c_y = H - 268, c_h = 92;
        canvas.stroke_rect(c_x, c_y, btn_w, c_h, 2, 0);
        int cw = font_.measure_width("取消", 34);
        font_.draw_text(canvas, c_x + (btn_w - cw) / 2, c_y + 58, "取消", 34, 0);

        int ok_x = W - 120 - btn_w, ok_y = H - 268, ok_h = 92;
        canvas.fill_rect(ok_x, ok_y, btn_w, ok_h, 0);
        int okw = font_.measure_width("确认退出", 34, true);
        font_.draw_text(canvas, ok_x + (btn_w - okw) / 2, ok_y + 58, "确认退出", 34, 255, true);
    }

    // Subtle footer version
    std::string ver = std::string("微信读书 for Kindle · ") + kAppVersion;
    int vw = font_.measure_width(ver, 22);
    font_.draw_text(canvas, (W - vw) / 2, H - 42, ver, 22, 100);

    display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
}

} // namespace wr
