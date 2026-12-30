#include "ui/profile_view.hpp"
#include "core/config.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <unordered_map>

namespace wr {

namespace {

std::string format_duration_zh(int64_t sec) {
    if (sec <= 0) return "0 分钟";
    int64_t total_min = sec / 60;
    if (total_min <= 0) return "<1 分钟";
    int64_t hrs = total_min / 60;
    int64_t mins = total_min % 60;
    if (hrs <= 0) return std::to_string(mins) + " 分钟";
    if (mins == 0) return std::to_string(hrs) + " 小时";
    return std::to_string(hrs) + "小时" + std::to_string(mins) + "分";
}

constexpr int kOfflinePerPage = 9;

// Compact ASCII QWERTY rows for entering WeRead API Key (wrk-...)
const char* const kKbRowsLower[4] = {
    "1234567890",
    "qwertyuiop",
    "asdfghjkl-",
    "^zxcvbnm_<" // ^ = Shift, < = Backspace
};
const char* const kKbRowsUpper[4] = {
    "1234567890",
    "QWERTYUIOP",
    "ASDFGHJKL-",
    "^ZXCVBNM_<"
};

} // namespace

ProfileView::ProfileView(WeReadApi& api, SyncService& sync, FontEngine& font, AppConfig& cfg)
    : api_(api), sync_(sync), font_(font), cfg_(cfg) {}

void ProfileView::enrich_top_books_from_shelf(std::vector<BookItem>& books) const {
    std::unordered_map<std::string, const BookItem*> by_id;
    for (const auto& s : shelf_books_) by_id[s.book_id] = &s;
    for (auto& b : books) {
        auto it = by_id.find(b.book_id);
        if (it != by_id.end()) {
            const BookItem* s = it->second;
            b.progress_pct = s->progress_pct;
            b.chapter_uid = s->chapter_uid;
            b.chapter_idx = s->chapter_idx;
            b.chapter_offset = s->chapter_offset;
            b.version = s->version;
            if (b.cover_url.empty()) b.cover_url = s->cover_url;
            if (b.format.empty()) b.format = s->format;
        }
    }
}

void ProfileView::refresh_official_stats(const std::string& mode) {
    stats_mode_ = mode;
    stats_error_.clear();
    if (cfg_.weread_api_key.empty()) {
        active_stats_ = ReadingStats{};
        return;
    }
    ReadingStats st;
    std::string err;
    if (api_.fetch_reading_stats(mode, st, &err)) {
        enrich_top_books_from_shelf(st.top_books);
        active_stats_ = st;
        if (mode == "overall") official_overall_ = st;
    } else {
        stats_error_ = err;
        active_stats_ = ReadingStats{};
        active_stats_.mode = mode;
    }
}

void ProfileView::enter(const std::vector<BookItem>& shelf_books) {
    confirm_logout_ = false;
    sub_view_ = SubView::Main;
    offline_page_ = 0;
    dirty_ = true;

    shelf_books_ = shelf_books;
    total_books_ = static_cast<int>(shelf_books.size());
    finished_books_ = 0;
    reading_books_ = 0;
    offline_books_ = 0;
    shelf_reading_sec_ = 0;
    offline_list_.clear();
    shelf_top_books_.clear();

    for (const auto& b : shelf_books) {
        if (b.progress_pct >= 100) ++finished_books_;
        else if (b.progress_pct > 0) ++reading_books_;
        if (api_.is_book_offline(b.book_id)) {
            ++offline_books_;
            offline_list_.push_back(b);
        }
        if (b.reading_time_sec > 0) {
            shelf_reading_sec_ += b.reading_time_sec;
            shelf_top_books_.push_back(b);
        }
    }
    std::sort(shelf_top_books_.begin(), shelf_top_books_.end(), [](const BookItem& a, const BookItem& b) {
        if (a.reading_time_sec != b.reading_time_sec) return a.reading_time_sec > b.reading_time_sec;
        return a.read_update_time > b.read_update_time;
    });
    if (shelf_top_books_.size() > 10) shelf_top_books_.resize(10);

    // Instant open: load cached profile & avatar from disk first (0 network latency!)
    api_.fetch_user_profile(profile_, nullptr, true);

    if (!profile_.avatar_url.empty() && (!has_avatar_ || cached_avatar_vid_ != profile_.user_vid)) {
        std::string avatar_path = cfg_.cache_dir() + "/covers/avatar_" +
                                  (profile_.user_vid.empty() ? std::string("me") : profile_.user_vid) + ".img";
        if (load_eink_image(avatar_path, 164, 164, avatar_img_, ImageFitMode::Cover)) {
            has_avatar_ = true;
            cached_avatar_vid_ = profile_.user_vid;
        }
    }

    if (cfg_.weread_api_key.empty()) {
        official_overall_ = ReadingStats{};
        active_stats_ = ReadingStats{};
        stats_error_.clear();
    }

    // Defer network refresh until AFTER first E-Ink paint, and throttle to at most once every 5 minutes
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    need_post_paint_refresh_ = (last_profile_sync_time_ == 0 || (now - last_profile_sync_time_) >= 300 ||
                                !has_avatar_ || (!cfg_.weread_api_key.empty() && !official_overall_.from_official_api));
}

ProfileAction ProfileView::handle_event(const InputEvent& ev) {
    if (ev.type == EventType::Quit) return ProfileAction::Quit;

    const int W = view_w_;
    const int H = view_h_;

    // ---- SubView: OfflineBooks ----
    if (sub_view_ == SubView::OfflineBooks) {
        int total_pages = std::max(1, (static_cast<int>(offline_list_.size()) + kOfflinePerPage - 1) / kOfflinePerPage);
        if (ev.type == EventType::SwipeLeft || ev.type == EventType::NextPage) {
            if (offline_page_ + 1 < total_pages) { ++offline_page_; dirty_ = true; }
            return ProfileAction::None;
        }
        if (ev.type == EventType::SwipeRight || ev.type == EventType::PrevPage) {
            if (offline_page_ > 0) { --offline_page_; dirty_ = true; }
            else { sub_view_ = SubView::Main; dirty_ = true; }
            return ProfileAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < 114) {
                if (ev.x < 260) { sub_view_ = SubView::Main; dirty_ = true; }
                return ProfileAction::None;
            }
            if (total_pages > 1 && ev.y >= H - 108) {
                if (ev.x < W / 2 && offline_page_ > 0) { --offline_page_; dirty_ = true; }
                else if (ev.x >= W / 2 && offline_page_ + 1 < total_pages) { ++offline_page_; dirty_ = true; }
                return ProfileAction::None;
            }
            const int list_top = 132;
            const int list_bottom = total_pages > 1 ? (H - 116) : (H - 64);
            const int row_h = std::max(100, (list_bottom - list_top) / kOfflinePerPage);
            if (ev.y >= list_top && ev.y < list_bottom) {
                int row = (ev.y - list_top) / row_h;
                int idx = offline_page_ * kOfflinePerPage + row;
                if (row >= 0 && row < kOfflinePerPage && idx >= 0 && idx < static_cast<int>(offline_list_.size())) {
                    selected_book_ = offline_list_[static_cast<size_t>(idx)];
                    sub_view_ = SubView::Main;
                    return ProfileAction::OpenBook;
                }
            }
        }
        return ProfileAction::None;
    }

    // ---- SubView: Top10 ----
    if (sub_view_ == SubView::Top10) {
        if (ev.type == EventType::SwipeRight || ev.type == EventType::PrevPage) {
            sub_view_ = SubView::Main;
            dirty_ = true;
            return ProfileAction::None;
        }
        if (ev.type == EventType::Tap) {
            const bool has_key = !cfg_.weread_api_key.empty();
            if (ev.y < 114) {
                if (ev.x < 240) {
                    sub_view_ = SubView::Main;
                    dirty_ = true;
                } else if (has_key && ev.x >= 250 && ev.x <= W - 220) {
                    // Centered segmented toggle: [ 书单 Top10 | 分类统计 ]
                    int new_tab = (ev.x < W / 2) ? 0 : 1;
                    if (new_tab != stats_tab_) {
                        stats_tab_ = new_tab;
                        dirty_ = true;
                    }
                }
                return ProfileAction::None;
            }
            if (has_key && ev.y >= 122 && ev.y <= 192) {
                static const char* kModes[4] = {"overall", "annually", "monthly", "weekly"};
                int tab = std::clamp(ev.x * 4 / W, 0, 3);
                if (stats_mode_ != kModes[tab]) {
                    refresh_official_stats(kModes[tab]);
                    dirty_ = true;
                }
                return ProfileAction::None;
            }
            if (has_key && stats_tab_ == 1) {
                return ProfileAction::None;
            }
            const auto& books = (has_key && active_stats_.from_official_api)
                                    ? active_stats_.top_books
                                    : shelf_top_books_;
            const int list_top = has_key ? 250 : 136;
            const int list_bottom = H - 64;
            const int row_h = std::max(90, (list_bottom - list_top) / 10);
            if (ev.y >= list_top && !books.empty()) {
                int idx = (ev.y - list_top) / row_h;
                if (idx >= 0 && idx < static_cast<int>(books.size())) {
                    const BookItem& chosen = books[static_cast<size_t>(idx)];
                    if (!chosen.book_id.empty()) {
                        selected_book_ = chosen;
                        sub_view_ = SubView::Main;
                        return ProfileAction::OpenBook;
                    }
                }
            }
        }
        return ProfileAction::None;
    }

    // ---- SubView: ApiKeyInput ----
    if (sub_view_ == SubView::ApiKeyInput) {
        if (ev.type == EventType::SwipeRight || ev.type == EventType::PrevPage) {
            sub_view_ = SubView::Main;
            dirty_ = true;
            return ProfileAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Top bar: left Cancel, right Save
            if (ev.y < 114) {
                if (ev.x < 260) {
                    sub_view_ = SubView::Main;
                    dirty_ = true;
                    return ProfileAction::None;
                }
                if (ev.x > W - 240) {
                    cfg_.weread_api_key = (api_key_draft_ == "wrk-") ? "" : api_key_draft_;
                    cfg_.save();
                    if (!cfg_.weread_api_key.empty()) {
                        refresh_official_stats("overall");
                    } else {
                        official_overall_ = ReadingStats{};
                        active_stats_ = ReadingStats{};
                        stats_error_.clear();
                    }
                    sub_view_ = SubView::Main;
                    dirty_ = true;
                    return ProfileAction::None;
                }
                return ProfileAction::None;
            }

            // [清空] button right of input box (y: 340..476, x: W-196..W-56)
            if (ev.y >= 336 && ev.y <= 480 && ev.x >= W - 210) {
                api_key_draft_.clear();
                api_key_status_.clear();
                dirty_ = true;
                return ProfileAction::None;
            }

            // On-screen ASCII keyboard (4 rows starting at y = H - 560)
            const int kb_top = H - 560;
            const int row_h = 104;
            const int kb_margin = 24;
            if (ev.y >= kb_top && ev.y < kb_top + 4 * row_h) {
                int r = (ev.y - kb_top) / row_h;
                const char* row_str = kb_shift_ ? kKbRowsUpper[r] : kKbRowsLower[r];
                int nkeys = 10;
                int key_w = (W - 2 * kb_margin) / nkeys;
                int c = std::clamp((ev.x - kb_margin) / key_w, 0, nkeys - 1);
                char ch = row_str[c];
                if (ch == '^') {
                    kb_shift_ = !kb_shift_;
                } else if (ch == '<') {
                    if (!api_key_draft_.empty()) api_key_draft_.pop_back();
                } else if (api_key_draft_.size() < 96) {
                    api_key_draft_.push_back(ch);
                    // One-shot Shift: automatically revert to lowercase after typing a letter
                    if (kb_shift_ && ch >= 'A' && ch <= 'Z') {
                        kb_shift_ = false;
                    }
                }
                dirty_ = true;
                return ProfileAction::None;
            }

            // Bottom split buttons: left [测试连接], right [保存并同步] (y: H - 120 .. H - 30)
            if (ev.y >= H - 130 && ev.y <= H - 20 && ev.x >= 56 && ev.x <= W - 56) {
                if (ev.x < W / 2) {
                    std::string test_key = (api_key_draft_ == "wrk-") ? "" : api_key_draft_;
                    if (test_key.empty()) {
                        api_key_status_ = "请先输入完整的 wrk- 密钥后再测试";
                    } else {
                        ReadingStats st;
                        std::string err;
                        if (api_.fetch_reading_stats("overall", st, &err, test_key)) {
                            api_key_status_ = "连接成功！官方总时长 " + format_duration_zh(st.total_read_sec) +
                                              " · 累计 " + std::to_string(st.read_days) + " 天";
                        } else {
                            api_key_status_ = "连接失败：" + (err.empty() ? "请检查密钥或网络" : err);
                        }
                    }
                    dirty_ = true;
                    return ProfileAction::None;
                }
                cfg_.weread_api_key = (api_key_draft_ == "wrk-") ? "" : api_key_draft_;
                cfg_.save();
                if (!cfg_.weread_api_key.empty()) {
                    refresh_official_stats("overall");
                } else {
                    official_overall_ = ReadingStats{};
                    active_stats_ = ReadingStats{};
                    stats_error_.clear();
                }
                sub_view_ = SubView::Main;
                dirty_ = true;
                return ProfileAction::None;
            }
        }
        return ProfileAction::None;
    }

    // ---- SubView: Main ----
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

        if (confirm_logout_) {
            if (ev.y >= H - 256 && ev.y <= H - 124) {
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

        // Top-left card [累计阅读时长] (y: 450..604, x: 64..W/2) -> open Top10
        if (ev.y >= 446 && ev.y <= 608 && ev.x >= 64 && ev.x <= W / 2 - 10) {
            sub_view_ = SubView::Top10;
            if (!cfg_.weread_api_key.empty() && !active_stats_.from_official_api) {
                refresh_official_stats(stats_mode_);
            }
            dirty_ = true;
            return ProfileAction::None;
        }

        // Top-right card [已离线下载] (y: 450..604, x: W/2..W-64) -> open OfflineBooks
        if (ev.y >= 446 && ev.y <= 608 && ev.x >= W / 2 + 10 && ev.x <= W - 64) {
            offline_page_ = 0;
            sub_view_ = SubView::OfflineBooks;
            dirty_ = true;
            return ProfileAction::None;
        }

        // [阅读时长前 10 名书单] banner button (y: 804..884)
        if (ev.y >= 798 && ev.y <= 890 && ev.x >= 56 && ev.x <= W - 56) {
            sub_view_ = SubView::Top10;
            if (!cfg_.weread_api_key.empty() && !active_stats_.from_official_api) {
                refresh_official_stats(stats_mode_);
            }
            dirty_ = true;
            return ProfileAction::None;
        }

        // [配置 API Key / 官方 API Key 已连接] pill button (y: 908..960, right half)
        if (ev.y >= 900 && ev.y <= 972 && ev.x >= W / 2 - 40 && ev.x <= W - 56) {
            api_key_draft_ = cfg_.weread_api_key.empty() ? "wrk-" : cfg_.weread_api_key;
            kb_shift_ = false;
            api_key_status_.clear();
            sub_view_ = SubView::ApiKeyInput;
            dirty_ = true;
            return ProfileAction::None;
        }

        // [检查更新] / [立即更新到 vX.Y.Z] button (y: H - 344 .. H - 258)
        if (ev.y >= H - 352 && ev.y <= H - 250 && ev.x >= 120 && ev.x <= W - 120) {
            if (update_installed_) {
                return ProfileAction::Quit;
            }
            if (update_checked_ && update_info_.has_update) {
                pending_ota_action_ = 2;
                update_progress_pct_ = 0;
                update_status_ = "正在连接服务器下载 " + update_info_.tag_name + "...";
            } else {
                pending_ota_action_ = 1;
                update_progress_pct_ = -1;
                update_status_ = "正在连接 GitHub 检查最新版本...";
            }
            dirty_ = true;
            return ProfileAction::None;
        }

        // [退出登录 / 切换账号] button (y: H - 228 .. H - 140)
        if (ev.y >= H - 236 && ev.y <= H - 132 && ev.x >= 120 && ev.x <= W - 120) {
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

    // ==================== SubView: OfflineBooks ====================
    if (sub_view_ == SubView::OfflineBooks) {
        font_.draw_text(canvas, 44, 74, "‹ 我的", 36, 0);
        std::string title = "已离线下载 (" + std::to_string(offline_list_.size()) + " 本)";
        int tw = font_.measure_width(title, 38, true);
        font_.draw_text(canvas, (W - tw) / 2, 76, title, 38, 0, true);

        int total_pages = std::max(1, (static_cast<int>(offline_list_.size()) + kOfflinePerPage - 1) / kOfflinePerPage);
        if (total_pages > 1) {
            std::string pinfo = std::to_string(offline_page_ + 1) + " / " + std::to_string(total_pages) + " 页";
            int pw = font_.measure_width(pinfo, 26);
            font_.draw_text(canvas, W - 48 - pw, 74, pinfo, 26, 40);
        }
        canvas.fill_rect(0, 112, W, 3, 0);

        if (offline_list_.empty()) {
            std::string empty = "暂无已离线下载的书籍";
            int ew = font_.measure_width(empty, 34);
            font_.draw_text(canvas, (W - ew) / 2, H / 2 - 20, empty, 34, 80);
            std::string sub = "在阅读菜单中点击「整本离线」即可下载";
            int sw = font_.measure_width(sub, 26);
            font_.draw_text(canvas, (W - sw) / 2, H / 2 + 34, sub, 26, 110);
        } else {
            const int list_top = 132;
            const int list_bottom = total_pages > 1 ? (H - 116) : (H - 64);
            const int row_h = std::max(100, (list_bottom - list_top) / kOfflinePerPage);
            int start = offline_page_ * kOfflinePerPage;
            int end = std::min(static_cast<int>(offline_list_.size()), start + kOfflinePerPage);

            for (int idx = start; idx < end; ++idx) {
                const auto& b = offline_list_[static_cast<size_t>(idx)];
                int row = idx - start;
                int ry = list_top + row * row_h;

                std::string badge = "已离线";
                int bw = font_.measure_width(badge, 22, true);
                int pill_w = bw + 24, pill_h = 38;
                int px = W - 48 - pill_w, py = ry + (row_h - pill_h) / 2;
                canvas.stroke_rect(px, py, pill_w, pill_h, 2, 0);
                font_.draw_text(canvas, px + 12, py + 27, badge, 22, 0, true);

                int tx = 56;
                int max_w = std::max(200, px - 24 - tx);
                font_.draw_text_clipped(canvas, tx, ry + 50, max_w, b.title, 32, 0, true);

                std::string sub = b.author.empty() ? "未知作者" : b.author;
                if (b.progress_pct >= 100) sub += "  ·  已读完";
                else if (b.progress_pct > 0) sub += "  ·  已读 " + std::to_string(b.progress_pct) + "%";
                else sub += "  ·  未读";
                font_.draw_text_clipped(canvas, tx, ry + 88, max_w, sub, 24, 80);

                if (idx + 1 < end) {
                    canvas.draw_hline(48, ry + row_h - 1, W - 96, 200);
                }
            }

            if (total_pages > 1) {
                canvas.draw_hline(48, H - 108, W - 96, 160);
                std::string prev_lbl = offline_page_ > 0 ? "‹ 上一页" : "‹ 已是首页";
                std::string next_lbl = (offline_page_ + 1 < total_pages) ? "下一页 ›" : "已是末页 ›";
                font_.draw_text(canvas, 72, H - 46, prev_lbl, 30, offline_page_ > 0 ? 0 : 140);
                int nw = font_.measure_width(next_lbl, 30);
                font_.draw_text(canvas, W - 72 - nw, H - 46, next_lbl, 30,
                                (offline_page_ + 1 < total_pages) ? 0 : 140);
            } else {
                std::string tip = "轻点任意书籍可直接打开阅读";
                int tipw = font_.measure_width(tip, 22);
                font_.draw_text(canvas, (W - tipw) / 2, H - 24, tip, 22, 100);
            }
        }

        display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
        return;
    }

    // ==================== SubView: Top10 ====================
    if (sub_view_ == SubView::Top10) {
        const bool has_key = !cfg_.weread_api_key.empty();
        const bool use_official = has_key && active_stats_.from_official_api;
        const auto& books = use_official ? active_stats_.top_books : shelf_top_books_;
        int64_t shown_total_sec = use_official
            ? active_stats_.total_read_sec
            : (shelf_reading_sec_ + sync_.total_session_seconds());

        font_.draw_text(canvas, 44, 74, "‹ 我的", 36, 0);
        if (has_key) {
            // Centered segmented toggle: [ 书单 Top10 | 分类统计 ]
            const int seg_w = 216;
            const int seg_h = 56;
            const int seg_x0 = W / 2 - seg_w;
            const int seg_y = 32;
            const char* seg_lbl[2] = {"书单 Top10", "分类统计"};
            for (int i = 0; i < 2; ++i) {
                int sx = seg_x0 + i * seg_w;
                bool active = (stats_tab_ == i);
                if (active) {
                    canvas.fill_rect(sx, seg_y, seg_w, seg_h, 0);
                    int lw = font_.measure_width(seg_lbl[i], 28, true);
                    font_.draw_text(canvas, sx + (seg_w - lw) / 2, seg_y + 38, seg_lbl[i], 28, 255, true);
                } else {
                    canvas.stroke_rect(sx, seg_y, seg_w, seg_h, 2, 0);
                    int lw = font_.measure_width(seg_lbl[i], 28);
                    font_.draw_text(canvas, sx + (seg_w - lw) / 2, seg_y + 38, seg_lbl[i], 28, 0);
                }
            }
        } else {
            int tw = font_.measure_width("阅读时长 Top 10", 38, true);
            font_.draw_text(canvas, (W - tw) / 2, 76, "阅读时长 Top 10", 38, 0, true);
        }

        char hbuf[32];
        std::snprintf(hbuf, sizeof(hbuf), "总 %.1fh", static_cast<double>(shown_total_sec) / 3600.0);
        int sw = font_.measure_width(hbuf, 26);
        font_.draw_text(canvas, W - 48 - sw, 74, hbuf, 26, 40);
        canvas.fill_rect(0, 112, W, 3, 0);

        if (has_key) {
            static const char* kModes[4] = {"overall", "annually", "monthly", "weekly"};
            static const char* kLabels[4] = {"总计", "今年", "本月", "本周"};
            int tab_w = (W - 96) / 4;
            for (int i = 0; i < 4; ++i) {
                int tx = 48 + i * tab_w;
                int ty = 128;
                int th = 56;
                bool active = (stats_mode_ == kModes[i]);
                if (active) {
                    canvas.fill_rect(tx, ty, tab_w, th, 0);
                    int lw = font_.measure_width(kLabels[i], 28, true);
                    font_.draw_text(canvas, tx + (tab_w - lw) / 2, ty + 38, kLabels[i], 28, 255, true);
                } else {
                    canvas.stroke_rect(tx, ty, tab_w, th, 2, 80);
                    int lw = font_.measure_width(kLabels[i], 28);
                    font_.draw_text(canvas, tx + (tab_w - lw) / 2, ty + 38, kLabels[i], 28, 30);
                }
            }

            std::string summary;
            if (!stats_error_.empty()) {
                summary = "官方接口异常：" + stats_error_ + "（已回退书架统计）";
            } else if (use_official) {
                summary = "官方总时长 " + format_duration_zh(active_stats_.total_read_sec) +
                          "  ·  阅读 " + std::to_string(active_stats_.read_days) + " 天" +
                          "  ·  日均 " + format_duration_zh(active_stats_.day_avg_sec);
            } else {
                summary = "正在读取官方数据...";
            }
            int smw = font_.measure_width(summary, 24);
            font_.draw_text_clipped(canvas, std::max(48, (W - smw) / 2), 226, W - 96, summary, 24, 50);
            canvas.draw_hline(48, 242, W - 96, 180);
        }

        if (has_key && stats_tab_ == 1) {
            // ---- Category Reading Time Breakdown (preferCategory) ----
            const auto& cats = active_stats_.categories;
            if (cats.empty()) {
                std::string empty = "当前周期暂无分类阅读统计";
                int ew = font_.measure_width(empty, 32);
                font_.draw_text(canvas, (W - ew) / 2, H / 2, empty, 32, 80);
            } else {
                const int list_top = 260;
                const int list_bottom = H - 72;
                const int row_h = std::min(136, std::max(108, (list_bottom - list_top) / static_cast<int>(cats.size())));
                int64_t max_cat_sec = 1;
                int64_t sum_cat_sec = 0;
                double max_w = 0.001;
                for (const auto& c : cats) {
                    max_cat_sec = std::max(max_cat_sec, c.reading_time_sec);
                    sum_cat_sec += c.reading_time_sec;
                    max_w = std::max(max_w, c.weight);
                }

                for (size_t i = 0; i < cats.size(); ++i) {
                    const auto& c = cats[i];
                    int ry = list_top + static_cast<int>(i) * row_h;

                    const int bx = 48, bs = 48, by = ry + 18;
                    std::string rstr = std::to_string(i + 1);
                    int rw = font_.measure_width(rstr, 26, true);
                    if (i < 3) {
                        canvas.fill_rect(bx, by, bs, bs, 0);
                        font_.draw_text(canvas, bx + (bs - rw) / 2, by + 34, rstr, 26, 255, true);
                    } else {
                        canvas.stroke_rect(bx, by, bs, bs, 2, 60);
                        font_.draw_text(canvas, bx + (bs - rw) / 2, by + 34, rstr, 26, 30, true);
                    }

                    int tx = bx + bs + 24;
                    std::string title_line = c.title;
                    if (c.reading_count > 0) {
                        title_line += "  (" + std::to_string(c.reading_count) + " 本)";
                    }
                    font_.draw_text_clipped(canvas, tx, ry + 50, W - tx - 260, title_line, 32, 0, true);

                    std::string dur;
                    if (c.reading_time_sec > 0) {
                        dur = format_duration_zh(c.reading_time_sec);
                        if (sum_cat_sec > 0) {
                            char pbuf[16];
                            std::snprintf(pbuf, sizeof(pbuf), " · %.0f%%",
                                          100.0 * static_cast<double>(c.reading_time_sec) / static_cast<double>(sum_cat_sec));
                            dur += pbuf;
                        }
                    } else {
                        char pbuf[24];
                        std::snprintf(pbuf, sizeof(pbuf), "偏好 %.0f%%", 100.0 * c.weight / max_w);
                        dur = pbuf;
                    }
                    int dw = font_.measure_width(dur, 26, true);
                    font_.draw_text(canvas, W - 52 - dw, ry + 50, dur, 26, 0, true);

                    // Full-width crisp E-Ink bar chart below title
                    int bar_x = tx;
                    int bar_y = ry + 76;
                    int bar_w = W - 52 - bar_x;
                    int bar_h = 16;
                    canvas.fill_rect(bar_x, bar_y, bar_w, bar_h, 230);
                    double ratio = (c.reading_time_sec > 0)
                        ? (static_cast<double>(c.reading_time_sec) / static_cast<double>(max_cat_sec))
                        : (c.weight / max_w);
                    int fill_w = std::max(10, static_cast<int>(bar_w * std::clamp(ratio, 0.0, 1.0)));
                    canvas.fill_rect(bar_x, bar_y, fill_w, bar_h, i < 3 ? 0 : 95);

                    if (i + 1 < cats.size()) {
                        canvas.draw_hline(48, ry + row_h - 1, W - 96, 205);
                    }
                }
            }

            std::string tip = "数据来自微信读书官方分类阅读统计（最多展示前 8 类）";
            int tipw = font_.measure_width(tip, 22);
            font_.draw_text_clipped(canvas, std::max(36, (W - tipw) / 2), H - 24, W - 72, tip, 22, 100);

            display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
            return;
        }

        if (books.empty()) {
            std::string empty = "暂无阅读时长记录";
            int ew = font_.measure_width(empty, 34);
            font_.draw_text(canvas, (W - ew) / 2, H / 2, empty, 34, 80);
        } else {
            const int list_top = has_key ? 250 : 136;
            const int list_bottom = H - 64;
            const int row_h = std::max(90, (list_bottom - list_top) / 10);
            int64_t max_sec = std::max<int64_t>(1, books[0].reading_time_sec);

            for (size_t i = 0; i < books.size(); ++i) {
                const auto& b = books[i];
                int ry = list_top + static_cast<int>(i) * row_h;

                const int bx = 48, bs = 48, by = ry + (row_h - bs) / 2 - 2;
                std::string rstr = std::to_string(i + 1);
                int rw = font_.measure_width(rstr, 26, true);
                if (i < 3) {
                    canvas.fill_rect(bx, by, bs, bs, 0);
                    font_.draw_text(canvas, bx + (bs - rw) / 2, by + 34, rstr, 26, 255, true);
                } else {
                    canvas.stroke_rect(bx, by, bs, bs, 2, 60);
                    font_.draw_text(canvas, bx + (bs - rw) / 2, by + 34, rstr, 26, 30, true);
                }

                std::string dur = format_duration_zh(b.reading_time_sec);
                int dw = font_.measure_width(dur, 26, true);
                font_.draw_text(canvas, W - 52 - dw, ry + 42, dur, 26, 0, true);

                int tx = bx + bs + 24;
                int title_max_w = std::max(200, (W - 52 - dw - 20) - tx);
                font_.draw_text_clipped(canvas, tx, ry + 42, title_max_w, b.title, 30, 0, true);

                std::string sub = b.author.empty() ? "未知作者" : b.author;
                if (b.progress_pct >= 100) sub += "  ·  已读完";
                else if (b.progress_pct > 0) sub += "  ·  " + std::to_string(b.progress_pct) + "%";
                font_.draw_text_clipped(canvas, tx, ry + 76, title_max_w, sub, 22, 80);

                const int bar_w = 170, bar_h = 8;
                int bar_x = W - 52 - bar_w;
                int bar_y = ry + 64;
                canvas.fill_rect(bar_x, bar_y, bar_w, bar_h, 225);
                int fill_w = std::max(6, static_cast<int>(bar_w * b.reading_time_sec / max_sec));
                canvas.fill_rect(bar_x, bar_y, fill_w, bar_h, i < 3 ? 0 : 90);

                if (i + 1 < books.size()) {
                    canvas.draw_hline(48, ry + row_h - 1, W - 96, 200);
                }
            }
        }

        std::string tip = has_key
            ? "轻点任意书籍可直接打开阅读"
            : "提示：在「我的」配置微信读书 API Key 可查看官方全历史与周/月/年精确统计";
        int tipw = font_.measure_width(tip, 22);
        font_.draw_text_clipped(canvas, std::max(36, (W - tipw) / 2), H - 24, W - 72, tip, 22, 100);

        display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
        return;
    }

    // ==================== SubView: ApiKeyInput ====================
    if (sub_view_ == SubView::ApiKeyInput) {
        font_.draw_text(canvas, 44, 74, "‹ 取消", 36, 0);
        int tw = font_.measure_width("配置微信读书 API Key", 36, true);
        font_.draw_text(canvas, (W - tw) / 2, 76, "配置微信读书 API Key", 36, 0, true);
        int svw = font_.measure_width("保存", 36, true);
        font_.draw_text(canvas, W - 48 - svw, 74, "保存", 36, 0, true);
        canvas.fill_rect(0, 112, W, 3, 0);

        font_.draw_text(canvas, 56, 178, "用于获取微信读书官方全历史阅读时长与 Top 10 书单：", 28, 0, true);
        font_.draw_text(canvas, 56, 224, "1. 打开手机微信读书 App →「微信读书 Skill」查看/复制 wrk- 密钥", 25, 50);
        font_.draw_text(canvas, 56, 264, "2. 在下方输入，或用 UniFiles 编辑 weread4kindle/config.json 粘贴", 25, 50);
        font_.draw_text(canvas, 56, 304, "   （留空保存可关闭官方接口，恢复使用书架统计）", 24, 90);

        // Larger 2-line input box (38px font + crisp solid black cursor bar) + [清空] button
        int box_x = 56, box_y = 340, box_w = W - 260, box_h = 136;
        canvas.stroke_rect(box_x, box_y, box_w, box_h, 3, 0);
        const int font_sz = 38;
        const int inner_w = box_w - 36;
        if (api_key_draft_.empty()) {
            // Draw crisp solid cursor bar at start + placeholder text
            canvas.fill_rect(box_x + 18, box_y + 22, 4, 42, 0);
            font_.draw_text_clipped(canvas, box_x + 30, box_y + 56, inner_w - 16,
                                    "输入 wrk-...", font_sz, 150);
        } else {
            // Wrap draft across up to 2 lines cleanly so long keys are 100% legible
            std::string line1, line2;
            size_t split = api_key_draft_.size();
            for (size_t i = 1; i <= api_key_draft_.size(); ++i) {
                if (font_.measure_width(api_key_draft_.substr(0, i), font_sz) > inner_w - 14) {
                    split = i - 1;
                    break;
                }
            }
            line1 = api_key_draft_.substr(0, split);
            if (split < api_key_draft_.size()) {
                line2 = api_key_draft_.substr(split);
            }
            font_.draw_text(canvas, box_x + 18, box_y + 56, line1, font_sz, 0);
            if (line2.empty()) {
                int cx = box_x + 18 + font_.measure_width(line1, font_sz) + 3;
                canvas.fill_rect(cx, box_y + 22, 4, 42, 0);
            } else {
                font_.draw_text_clipped(canvas, box_x + 18, box_y + 112, inner_w - 14, line2, font_sz, 0);
                int cx = box_x + 18 + std::min(inner_w - 10, font_.measure_width(line2, font_sz)) + 3;
                canvas.fill_rect(cx, box_y + 78, 4, 42, 0);
            }
        }

        int cl_x = W - 188, cl_y = 340, cl_w = 132, cl_h = 136;
        canvas.stroke_rect(cl_x, cl_y, cl_w, cl_h, 2, 0);
        int clw = font_.measure_width("清空", 30);
        font_.draw_text(canvas, cl_x + (cl_w - clw) / 2, cl_y + 78, "清空", 30, 0);

        std::string len_txt = "已输入 " + std::to_string(api_key_draft_.size()) + " 字符" +
                              (kb_shift_ ? "   [临时大写 · 输完1个字母自动切回小写]" : "   [小写模式]");
        font_.draw_text(canvas, 56, 518, len_txt, 24, 80);

        // Live connection test feedback banner (right above keyboard)
        if (!api_key_status_.empty()) {
            int st_y = 548;
            canvas.fill_rect(56, st_y, W - 112, 58, 240);
            canvas.stroke_rect(56, st_y, W - 112, 58, 2, 0);
            font_.draw_text_clipped(canvas, 76, st_y + 39, W - 152, api_key_status_, 26, 0, true);
        }

        // On-screen ASCII QWERTY keyboard
        const int kb_top = H - 560;
        const int row_h = 104;
        const int kb_margin = 24;
        const int nkeys = 10;
        const int key_w = (W - 2 * kb_margin) / nkeys;
        for (int r = 0; r < 4; ++r) {
            const char* row_str = kb_shift_ ? kKbRowsUpper[r] : kKbRowsLower[r];
            for (int c = 0; c < nkeys; ++c) {
                int kx = kb_margin + c * key_w + 4;
                int ky = kb_top + r * row_h + 6;
                int kw = key_w - 8;
                int kh = row_h - 12;
                char ch = row_str[c];
                std::string lbl;
                bool active_shift = (ch == '^' && kb_shift_);
                if (ch == '^') lbl = "⇧";
                else if (ch == '<') lbl = "⌫";
                else lbl = std::string(1, ch);

                if (active_shift) {
                    canvas.fill_rect(kx, ky, kw, kh, 0);
                    int lw = font_.measure_width(lbl, 34, true);
                    font_.draw_text(canvas, kx + (kw - lw) / 2, ky + 58, lbl, 34, 255, true);
                } else {
                    canvas.stroke_rect(kx, ky, kw, kh, 2, 0);
                    int lw = font_.measure_width(lbl, 34, true);
                    font_.draw_text(canvas, kx + (kw - lw) / 2, ky + 58, lbl, 34, 0, true);
                }
            }
        }

        // Bottom split action buttons: [ 测试连接 ] | [ 保存并同步 ]
        const int btn_gap = 28;
        const int btn_w = (W - 112 - btn_gap) / 2;
        const int sby = H - 118, sbh = 86;

        int tbx = 56;
        canvas.stroke_rect(tbx, sby, btn_w, sbh, 3, 0);
        std::string tblbl = "测试连接";
        int tblw = font_.measure_width(tblbl, 32, true);
        font_.draw_text(canvas, tbx + (btn_w - tblw) / 2, sby + 55, tblbl, 32, 0, true);

        int sbx = 56 + btn_w + btn_gap;
        canvas.fill_rect(sbx, sby, btn_w, sbh, 0);
        std::string sblbl = "保存并同步";
        int sblw = font_.measure_width(sblbl, 32, true);
        font_.draw_text(canvas, sbx + (btn_w - sblw) / 2, sby + 55, sblbl, 32, 255, true);

        display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
        return;
    }

    // ==================== SubView: Main ====================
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

    // ---- Account Card (y: 148..340) ----
    const int ax = 64, ay = 152, asize = 164;
    canvas.fill_rect(ax + 5, ay + 5, asize, asize, 210);
    canvas.fill_rect(ax, ay, asize, asize, 240);
    if (has_avatar_) {
        int draw_w = std::min(asize, avatar_img_.width);
        int draw_h = std::min(asize, avatar_img_.height);
        canvas.blit_gray(ax, ay, draw_w, draw_h, avatar_img_.pixels.data());
    } else {
        std::string init = !profile_.name.empty() ? profile_.name.substr(0, 1) : "我";
        int iw = font_.measure_width(init, 64, true);
        font_.draw_text(canvas, ax + (asize - iw) / 2, ay + 104, init, 64, 0, true);
    }
    canvas.stroke_rect(ax, ay, asize, asize, 3, 0);

    int tx = ax + asize + 40;
    std::string display_name = !profile_.name.empty() ? profile_.name : "微信读书用户";
    font_.draw_text_clipped(canvas, tx, ay + 52, W - tx - 56, display_name, 44, 0, true);

    if (!profile_.member_label.empty()) {
        int mw = font_.measure_width(profile_.member_label, 24, true);
        int pill_w = mw + 28;
        int pill_h = 38;
        int py = ay + 70;
        if (profile_.is_paying_member || profile_.is_trial_member) {
            canvas.fill_rect(tx, py, pill_w, pill_h, 0);
            font_.draw_text(canvas, tx + 14, py + 27, profile_.member_label, 24, 255, true);
        } else {
            canvas.stroke_rect(tx, py, pill_w, pill_h, 2, 80);
            font_.draw_text(canvas, tx + 14, py + 27, profile_.member_label, 24, 60, false);
        }
    }

    std::string id_line = "账号 ID: " + (!profile_.user_vid.empty() ? profile_.user_vid : "未获取");
    if (!profile_.location.empty()) id_line += "  ·  " + profile_.location;
    font_.draw_text_clipped(canvas, tx, ay + 146, W - tx - 56, id_line, 26, 50);

    canvas.draw_hline(56, 360, W - 112, 160);

    // ---- Reading Stats Section (y: 416..966) ----
    font_.draw_text(canvas, 64, 420, "阅读统计", 34, 0, true);

    const int card_gap = 32;
    const int card_w = (W - 128 - card_gap) / 2;
    const int card_h = 154;
    const bool has_official = official_overall_.from_official_api;
    int64_t grand_sec = has_official
        ? official_overall_.total_read_sec
        : (shelf_reading_sec_ + sync_.total_session_seconds());

    struct StatItem { std::string val; std::string label; };
    StatItem stats[4] = {
        {format_duration_zh(grand_sec),                                     has_official ? "官方总阅读时长 ›" : "书架阅读时长 ›"},
        {std::to_string(offline_books_) + " 本",                            "已离线下载 ›"},
        {std::to_string(total_books_) + " 本",                              "书架藏书"},
        {std::to_string(finished_books_) + " / " + std::to_string(reading_books_), "已读完 / 在读"}
    };

    for (int i = 0; i < 4; ++i) {
        int r = i / 2;
        int c = i % 2;
        int cx = 64 + c * (card_w + card_gap);
        int cy = 450 + r * (card_h + 22);
        canvas.stroke_rect(cx, cy, card_w, card_h, 2, 0);

        int val_sz = (font_.measure_width(stats[i].val, 40, true) > card_w - 36) ? 34 : 40;
        int vw = font_.measure_width(stats[i].val, val_sz, true);
        font_.draw_text_clipped(canvas, cx + std::max(16, (card_w - vw) / 2), cy + 74,
                                card_w - 32, stats[i].val, val_sz, 0, true);

        int lw = font_.measure_width(stats[i].label, 26);
        font_.draw_text(canvas, cx + (card_w - lw) / 2, cy + 124, stats[i].label, 26, 50);
    }

    // Clickable Top 10 reading time leaderboard banner (y: 804..884)
    canvas.stroke_rect(64, 804, W - 128, 80, 2, 0);
    font_.draw_text(canvas, 92, 855, "阅读时长前 10 名书单", 30, 0, true);
    std::string top_right = has_official ? "官方全历史  ›" : "书架统计  ›";
    int trw = font_.measure_width(top_right, 26);
    font_.draw_text(canvas, W - 92 - trw, 854, top_right, 26, 50);

    // Session time + [配置 API Key] pill row (y: 908..960, well above bottom buttons!)
    int sess_min = sync_.total_session_seconds() / 60;
    std::string left_meta = has_official
        ? ("累计阅读 " + std::to_string(official_overall_.read_days) + " 天 · 本次 " + std::to_string(sess_min) + " 分钟")
        : ("本次阅读 " + std::to_string(sess_min) + " 分钟");
    font_.draw_text_clipped(canvas, 68, 944, W / 2 - 20, left_meta, 24, 70);

    std::string key_lbl = cfg_.weread_api_key.empty()
        ? "配置官方 API Key ›"
        : (has_official ? "官方 API Key 已连接" : "修改官方 API Key ›");
    int klw = font_.measure_width(key_lbl, 24, true);
    int kpw = klw + 32, kph = 48;
    int kpx = W - 64 - kpw, kpy = 910;
    canvas.stroke_rect(kpx, kpy, kpw, kph, 2, 0);
    font_.draw_text(canvas, kpx + 16, kpy + 33, key_lbl, 24, 0, true);

    canvas.draw_hline(56, 1002, W - 112, 200);

    // ---- OTA Online Update & Account Action Section (anchored cleanly from bottom H) ----
    auto draw_ota_status_strip = [&](bool partial_flush) {
        int strip_y = H - 418;
        int strip_h = 68;
        canvas.fill_rect(48, strip_y, W - 96, strip_h, 255);
        if (!update_status_.empty()) {
            int text_y = (update_progress_pct_ >= 0) ? (H - 384) : (H - 368);
            int usw = font_.measure_width(update_status_, 25);
            font_.draw_text_clipped(canvas, std::max(48, (W - usw) / 2), text_y, W - 96, update_status_, 25, 20);
        }
        if (update_progress_pct_ >= 0) {
            int px = 140, py = H - 366, pw = W - 280, ph = 12;
            canvas.fill_rect(px, py, pw, ph, 224);
            canvas.stroke_rect(px, py, pw, ph, 1, 80);
            int fw = pw * std::clamp(update_progress_pct_, 0, 100) / 100;
            if (fw > 0) canvas.fill_rect(px, py, fw, ph, 0);
        }
        if (partial_flush) {
            Rect r{48, strip_y, W - 96, strip_h};
            display.present(canvas.data(), RefreshMode::QualityPartial, &r);
        }
    };

    if (!confirm_logout_) {
        draw_ota_status_strip(false);

        int ubx = 140, uby = H - 344, ubw = W - 280, ubh = 86;
        bool highlight_upd = (update_checked_ && update_info_.has_update) || update_installed_;
        std::string ulbl = update_installed_
            ? "更新完成 · 点击退出应用"
            : ((pending_ota_action_ == 1)
                   ? "正在检查更新..."
                   : ((pending_ota_action_ == 2)
                          ? ("正在下载 " + update_info_.tag_name + "...")
                          : ((update_checked_ && update_info_.has_update)
                                 ? ("立即无线更新到 " + update_info_.tag_name)
                                 : "检查在线更新")));
        if (highlight_upd) {
            canvas.fill_rect(ubx, uby, ubw, ubh, 0);
            int ulw = font_.measure_width(ulbl, 32, true);
            font_.draw_text(canvas, ubx + (ubw - ulw) / 2, uby + 55, ulbl, 32, 255, true);
        } else {
            canvas.stroke_rect(ubx, uby, ubw, ubh, 2, 0);
            int ulw = font_.measure_width(ulbl, 32, true);
            font_.draw_text(canvas, ubx + (ubw - ulw) / 2, uby + 55, ulbl, 32, 0, true);
        }

        int bx = 140, by = H - 228, bw = W - 280, bh = 88;
        canvas.stroke_rect(bx, by, bw, bh, 3, 0);
        std::string lbl = "退出登录 / 切换账号";
        int lw = font_.measure_width(lbl, 34, true);
        font_.draw_text(canvas, bx + (bw - lw) / 2, by + 57, lbl, 34, 0, true);
    } else {
        std::string q = "确认退出当前账号并重新扫码登录？";
        int qw = font_.measure_width(q, 30);
        font_.draw_text(canvas, (W - qw) / 2, H - 282, q, 30, 0);

        int btn_w = std::min(380, (W - 280) / 2);
        int c_x = 120, c_y = H - 246, c_h = 88;
        canvas.stroke_rect(c_x, c_y, btn_w, c_h, 2, 0);
        int cw = font_.measure_width("取消", 34);
        font_.draw_text(canvas, c_x + (btn_w - cw) / 2, c_y + 56, "取消", 34, 0);

        int ok_x = W - 120 - btn_w, ok_y = H - 246, ok_h = 88;
        canvas.fill_rect(ok_x, ok_y, btn_w, ok_h, 0);
        int okw = font_.measure_width("确认退出", 34, true);
        font_.draw_text(canvas, ok_x + (btn_w - okw) / 2, ok_y + 56, "确认退出", 34, 255, true);
    }

    // Subtle footer version
    std::string ver = std::string("微信读书 for Kindle · ") + kAppVersion;
    int vw = font_.measure_width(ver, 22);
    font_.draw_text(canvas, (W - vw) / 2, H - 42, ver, 22, 100);

    display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);

    // Execute deferred OTA network work AFTER initial feedback is already visible on E-Ink!
    if (pending_ota_action_ == 1) {
        pending_ota_action_ = 0;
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
        dirty_ = true;
        render(canvas, display, false);
    } else if (pending_ota_action_ == 2) {
        pending_ota_action_ = 0;
        std::string err;
        int last_shown_pct = -1;
        bool shown_extract = false;
        int64_t expected_total = update_info_.size_bytes;
        auto prog_cb = [&](int64_t dl_now, int64_t dl_total) -> bool {
            int64_t tot = (dl_total > 0) ? dl_total : expected_total;
            int pct = (tot > 0) ? static_cast<int>(std::clamp<int64_t>(dl_now * 100 / tot, 0, 100)) : 0;
            if (pct >= 100 && !shown_extract) {
                shown_extract = true;
                update_progress_pct_ = 100;
                update_status_ = "下载完成，正在解压校验并安装...";
                draw_ota_status_strip(true);
            } else if (last_shown_pct < 0 || pct - last_shown_pct >= 12) {
                last_shown_pct = pct;
                update_progress_pct_ = pct;
                char pbuf[96];
                if (tot > 0) {
                    std::snprintf(pbuf, sizeof(pbuf), "正在下载 %s · %.1f / %.1f MB (%d%%)",
                                  update_info_.tag_name.c_str(),
                                  static_cast<double>(dl_now) / 1048576.0,
                                  static_cast<double>(tot) / 1048576.0, pct);
                } else {
                    std::snprintf(pbuf, sizeof(pbuf), "正在下载 %s · %.1f MB...",
                                  update_info_.tag_name.c_str(),
                                  static_cast<double>(dl_now) / 1048576.0);
                }
                update_status_ = pbuf;
                draw_ota_status_strip(true);
            }
            return true;
        };

        if (api_.install_app_update(update_info_, prog_cb, &err)) {
            update_installed_ = true;
            update_progress_pct_ = -1;
            update_status_ = "已更新至 " + update_info_.tag_name + "！点击下方按钮退出重进生效";
        } else {
            update_progress_pct_ = -1;
            update_status_ = err.empty() ? "下载安装失败，请重试" : err;
        }
        dirty_ = true;
        render(canvas, display, false);
    } else if (need_post_paint_refresh_ && sub_view_ == SubView::Main) {
        need_post_paint_refresh_ = false;
        last_profile_sync_time_ = static_cast<int64_t>(std::time(nullptr));

        bool changed = false;
        UserProfile fresh;
        if (api_.fetch_user_profile(fresh, nullptr, false)) {
            if (fresh.name != profile_.name || fresh.user_vid != profile_.user_vid ||
                fresh.avatar_url != profile_.avatar_url || fresh.location != profile_.location) {
                profile_ = std::move(fresh);
                changed = true;
            }
        }
        if (!profile_.avatar_url.empty() && (!has_avatar_ || cached_avatar_vid_ != profile_.user_vid)) {
            std::string avatar_path;
            if (api_.fetch_avatar(profile_.user_vid, profile_.avatar_url, avatar_path) &&
                load_eink_image(avatar_path, 164, 164, avatar_img_, ImageFitMode::Cover)) {
                has_avatar_ = true;
                cached_avatar_vid_ = profile_.user_vid;
                changed = true;
            }
        }
        if (!cfg_.weread_api_key.empty()) {
            int64_t prev_sec = official_overall_.total_read_sec;
            refresh_official_stats("overall");
            if (official_overall_.from_official_api && official_overall_.total_read_sec != prev_sec) {
                changed = true;
            }
        }
        if (changed) {
            dirty_ = true;
            render(canvas, display, false);
        }
    }
}

} // namespace wr
