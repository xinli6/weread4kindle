#include "ui/shelf_view.hpp"
#include "render/image.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace wr {

namespace {
constexpr int kGridTop    = 118;
constexpr int kGridMargin = 48;
constexpr int kColGap     = 40;

// Split UTF-8 title into up to 2 balanced lines that fit within max_w
std::vector<std::string> wrap_two_lines(const std::string& text, FontEngine& font, int px, int max_w) {
    if (font.measure_width(text, px) <= max_w) return {text};
    size_t pos = 0;
    int cur_w = 0;
    size_t split = 0;
    while (pos < text.size()) {
        size_t prev = pos;
        uint32_t cp = utf8_next(text, pos);
        if (cp == 0) break;
        int adv = font.get_glyph(cp, px).advance_x;
        if (cur_w + adv > max_w && prev > 0) {
            split = prev;
            break;
        }
        cur_w += adv;
        split = pos;
    }
    if (split == 0 || split >= text.size()) return {text};
    return {text.substr(0, split), text.substr(split)};
}

// Wrap UTF-8 text into up to max_lines lines within max_w, appending "…" if truncated
std::vector<std::string> wrap_lines_ellipsis(const std::string& text, FontEngine& font,
                                             int px, int max_w, int max_lines, bool bold = false) {
    std::vector<std::string> lines;
    if (text.empty() || max_lines <= 0 || max_w <= 0) return lines;
    const int ell_w = font.measure_width("…", px, bold);
    size_t pos = 0;
    while (pos < text.size() && static_cast<int>(lines.size()) < max_lines) {
        bool is_last = (static_cast<int>(lines.size()) == max_lines - 1);
        size_t line_start = pos;
        size_t last_fit_ell = pos;
        int cur_w = 0;
        bool overflow = false;
        while (pos < text.size()) {
            size_t prev = pos;
            uint32_t cp = utf8_next(text, pos);
            if (cp == 0) break;
            if (cp == '\n' || cp == '\r') {
                pos = prev + 1;
                break;
            }
            int adv = font.get_glyph(cp, px, bold).advance_x;
            if (cur_w + adv <= max_w - ell_w) {
                last_fit_ell = pos;
            }
            if (cur_w + adv > max_w && prev > line_start) {
                pos = prev;
                overflow = true;
                break;
            }
            cur_w += adv;
        }
        if (is_last && (overflow || pos < text.size())) {
            size_t cut = (last_fit_ell > line_start) ? last_fit_ell : pos;
            lines.push_back(text.substr(line_start, cut - line_start) + "…");
            break;
        }
        lines.push_back(text.substr(line_start, pos - line_start));
    }
    return lines;
}
} // namespace

ShelfView::ShelfView(WeReadApi& api, DownloadManager& download_mgr, FontEngine& font)
    : api_(api), download_mgr_(download_mgr), font_(font) {}

void ShelfView::enter(bool prefer_cache) {
    page_ = 0;
    partial_refresh_next_ = false;
    reload(prefer_cache);
}

void ShelfView::resume() {
    partial_refresh_next_ = false;
    dirty_ = true;
}

void ShelfView::tick(int64_t now_sec) {
    std::string done_bid, notice_msg;
    if (download_mgr_.pop_notice(done_bid, notice_msg)) {
        dl_toast_ = notice_msg;
        dl_toast_until_ = now_sec + 6;
        last_dl_done_ = -1;
        last_dl_queued_ = -1;
        last_dl_book_.clear();
        partial_refresh_next_ = true;
        dirty_ = true;
        return;
    }
    auto sum = download_mgr_.active_summary();
    if (sum.active) {
        bool book_changed = (sum.book_id != last_dl_book_ || sum.queued_count != last_dl_queued_);
        bool progress_due = (sum.done != last_dl_done_ && (now_sec - last_dl_render_time_ >= 2 || last_dl_done_ < 0));
        if (book_changed || progress_due) {
            last_dl_done_ = sum.done;
            last_dl_book_ = sum.book_id;
            last_dl_queued_ = sum.queued_count;
            last_dl_render_time_ = now_sec;
            partial_refresh_next_ = true;
            dirty_ = true;
        }
    } else if (last_dl_done_ >= 0) {
        last_dl_done_ = -1;
        last_dl_queued_ = -1;
        last_dl_render_time_ = 0;
        last_dl_book_.clear();
        partial_refresh_next_ = true;
        dirty_ = true;
    }
    if (!dl_toast_.empty() && now_sec >= dl_toast_until_) {
        dl_toast_.clear();
        partial_refresh_next_ = true;
        dirty_ = true;
    }
}

void ShelfView::bump_book_to_top(const std::string& book_id) {
    if (book_id.empty()) {
        dirty_ = true;
        return;
    }
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    api_.touch_book_read_time(book_id, now);
    for (size_t i = 0; i < books_.size(); ++i) {
        if (books_[i].book_id == book_id) {
            books_[i].read_update_time = now;
            sort_bookshelf(books_);
            size_t new_idx = 0;
            for (size_t j = 0; j < books_.size(); ++j) {
                if (books_[j].book_id == book_id) { new_idx = j; break; }
            }
            page_ = static_cast<int>(new_idx) / std::max(1, items_per_page());
            dirty_ = true;
            return;
        }
    }
    dirty_ = true;
}

void ShelfView::toggle_book_pin(const std::string& book_id) {
    if (book_id.empty()) return;
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    bool new_pinned = !detail_shelf_book_.is_top;
    api_.set_book_pinned(book_id, new_pinned, now);

    detail_shelf_book_.is_top = new_pinned;
    detail_shelf_book_.pinned_at = new_pinned ? now : 0;
    detail_info_.book.is_top = new_pinned;
    detail_info_.book.pinned_at = detail_shelf_book_.pinned_at;

    for (auto& b : books_) {
        if (b.book_id == book_id) {
            b.is_top = new_pinned;
            b.pinned_at = detail_shelf_book_.pinned_at;
            break;
        }
    }
    sort_bookshelf(books_);
    if (new_pinned) {
        page_ = 0;
    } else if (page_ >= total_pages()) {
        page_ = std::max(0, total_pages() - 1);
    }

    dl_toast_ = (new_pinned ? "已置顶《" : "已取消置顶《") + detail_shelf_book_.title + "》";
    dl_toast_until_ = now + 4;
    dirty_ = true;
}

void ShelfView::clear_state() {
    books_.clear();
    cover_cache_.clear();
    mp_title_cache_.clear();
    page_ = 0;
    status_msg_.clear();
    dirty_ = true;
}

void ShelfView::reload(bool prefer_cache) {
    status_msg_.clear();
    if (!prefer_cache) mp_title_cache_.clear();
    std::string err;
    if (!api_.fetch_bookshelf(books_, &err, prefer_cache)) {
        status_msg_ = err;
    }
    dirty_ = true;
}

void ShelfView::draw_mp_cover(Canvas& canvas, const BookItem& b, int cx, int cy, int cover_w, int cover_h) {
    // Official WeRead WeChat Official Account (公众号) card style adapted for crisp E-Ink:
    // - White top band + gentle concave-upward parabolic arc into a medium-dark shaded card body
    // - Circular account avatar centered across the arc
    // - Bold white latest article title (up to 3 lines with ellipsis)
    // - Small white account name centered at bottom
    const int y_edge = cover_h * 16 / 100;
    const int y_mid  = cover_h * 22 / 100;
    const uint8_t kBodyGray = 96; // High-contrast medium-dark E-Ink gray for crisp white bold text

    canvas.fill_rect(cx, cy, cover_w, cover_h, 255);
    const float half_w = std::max(1.0f, cover_w * 0.5f);
    for (int dx = 0; dx < cover_w; ++dx) {
        float t = (static_cast<float>(dx) - half_w) / half_w;
        float arc_yf = static_cast<float>(y_mid) - static_cast<float>(y_mid - y_edge) * (t * t);
        int arc_y = static_cast<int>(arc_yf);
        if (arc_y < 0) arc_y = 0;
        if (arc_y < cover_h) {
            // Subtle 1px anti-aliased transition pixel on the curve
            float frac = arc_yf - static_cast<float>(arc_y);
            uint8_t aa = static_cast<uint8_t>(kBodyGray + (255 - kBodyGray) * frac);
            canvas.set_pixel(cx + dx, cy + arc_y, aa);
            if (arc_y + 1 < cover_h) {
                canvas.draw_vline(cx + dx, cy + arc_y + 1, cover_h - (arc_y + 1), kBodyGray);
            }
        }
    }

    // Centered circular avatar spanning the arc boundary
    const int diam = std::max(56, cover_w * 34 / 100);
    const int r = diam / 2;
    const int acx = cx + cover_w / 2;
    const int acy = cy + y_mid;
    const int ax0 = acx - r;
    const int ay0 = acy - r;

    // Fetch & cache square avatar at diam x diam
    std::string av_key = b.book_id + "@mp" + std::to_string(diam);
    const GrayImage* av_img = nullptr;
    auto cit = cover_cache_.find(av_key);
    if (cit != cover_cache_.end() && cit->second.width == diam && cit->second.height == diam) {
        av_img = &cit->second;
    } else if (!b.cover_url.empty()) {
        std::string cover_path;
        GrayImage gi;
        if (api_.fetch_cover(b.book_id, b.cover_url, cover_path) &&
            load_eink_image(cover_path, diam, diam, gi, ImageFitMode::Cover)) {
            if (cover_cache_.size() >= 48) cover_cache_.clear();
            auto [it, _] = cover_cache_.emplace(av_key, std::move(gi));
            av_img = &it->second;
        }
    }

    const int r2 = r * r;
    const int r_outer2 = (r + 1) * (r + 1);
    const int r_inner2 = (r - 1) * (r - 1);
    for (int py = -1; py <= diam; ++py) {
        int dy = py - r;
        for (int px = -1; px <= diam; ++px) {
            int dx = px - r;
            int d2 = dx * dx + dy * dy;
            if (d2 > r_outer2) continue;
            if (d2 > r_inner2) {
                // Crisp subtle ring so even white-background logos stand out cleanly on the white top band
                canvas.set_pixel(ax0 + px, ay0 + py, (d2 <= r2) ? 230 : 205);
            } else if (av_img && px >= 0 && px < av_img->width && py >= 0 && py < av_img->height) {
                canvas.set_pixel(ax0 + px, ay0 + py,
                                 av_img->pixels[static_cast<size_t>(py * av_img->width + px)]);
            } else {
                canvas.set_pixel(ax0 + px, ay0 + py, 250);
            }
        }
    }
    if (!av_img && !b.title.empty()) {
        size_t p = 0;
        utf8_next(b.title, p);
        std::string first_ch = b.title.substr(0, p);
        int fw = font_.measure_width(first_ch, std::max(24, diam / 2), true);
        font_.draw_text(canvas, acx - fw / 2, acy + std::max(24, diam / 2) / 3,
                        first_ch, std::max(24, diam / 2), 60, true);
    }

    // Latest article title (non-blocking local cache during normal render; network only on manual refresh)
    std::string latest_title;
    auto mit = mp_title_cache_.find(b.book_id);
    if (mit != mp_title_cache_.end()) {
        latest_title = mit->second;
    } else {
        latest_title = api_.fetch_mp_latest_title(b.book_id, b.version, allow_mp_net_refresh_);
        if (!latest_title.empty() || allow_mp_net_refresh_) {
            mp_title_cache_[b.book_id] = latest_title;
        }
    }
    if (latest_title.empty()) latest_title = b.title;

    const int pad_x = std::max(16, cover_w * 10 / 100);
    const int text_max_w = std::max(40, cover_w - pad_x * 2);
    const int title_px = std::clamp(cover_w / 10, 20, 28);
    const int line_h = title_px * 135 / 100;
    auto lines = wrap_lines_ellipsis(latest_title, font_, title_px, text_max_w, 3, true);

    const int content_top = acy + r + 14;
    const int footer_y = cy + cover_h - std::max(14, cover_h / 18);
    const int content_bot = footer_y - std::max(26, cover_h / 11);
    const int total_th = static_cast<int>(lines.size()) * line_h;
    int start_y = content_top + std::max(0, (content_bot - content_top - total_th) / 2) + title_px;

    for (size_t li = 0; li < lines.size(); ++li) {
        font_.draw_text_clipped(canvas, cx + pad_x, start_y + static_cast<int>(li) * line_h,
                                text_max_w, lines[li], title_px, 255, true);
    }

    // Small white official account name centered at bottom of card
    const int name_px = std::clamp(cover_w / 15, 16, 20);
    int nw = std::min(text_max_w, font_.measure_width(b.title, name_px));
    font_.draw_text_clipped(canvas, cx + (cover_w - nw) / 2, footer_y, text_max_w, b.title, name_px, 245);
}

int ShelfView::total_pages() const {
    if (books_.empty()) return 1;
    int per = std::max(1, items_per_page());
    return static_cast<int>((books_.size() + per - 1) / per);
}

void ShelfView::open_book_detail(const BookItem& book) {
    detail_open_ = true;
    detail_show_toc_ = false;
    detail_shelf_book_ = book;
    detail_intro_page_ = 0;
    detail_toc_page_ = 0;
    detail_chapters_.clear();
    detail_info_ = BookDetailInfo{};
    detail_info_.book = book;
    if (!api_.fetch_book_info(book.book_id, detail_info_)) {
        detail_info_.book = book;
    } else {
        // Preserve shelf progress/chapter/readingTime info
        detail_info_.book.progress_pct = book.progress_pct;
        detail_info_.book.chapter_uid = book.chapter_uid;
        detail_info_.book.chapter_idx = book.chapter_idx;
        detail_info_.book.chapter_offset = book.chapter_offset;
        detail_info_.book.reading_time_sec = book.reading_time_sec;
        detail_info_.book.is_top = book.is_top;
        detail_info_.book.pinned_at = book.pinned_at;
        if (detail_info_.book.title.empty()) detail_info_.book.title = book.title;
        if (detail_info_.book.author.empty()) detail_info_.book.author = book.author;
        if (detail_info_.book.cover_url.empty()) detail_info_.book.cover_url = book.cover_url;
    }

    // Pre-wrap intro text into lines for clean pagination
    detail_intro_lines_.clear();
    std::string intro = detail_info_.intro.empty()
        ? "暂无本书简介，点击「开始阅读」即可直接打开阅读。"
        : detail_info_.intro;
    int max_w = std::max(300, view_w_ - 112);
    size_t pos = 0;
    while (pos < intro.size()) {
        size_t line_start = pos;
        int cur_w = 0;
        while (pos < intro.size()) {
            if (intro[pos] == '\n') { ++pos; break; }
            size_t prev = pos;
            uint32_t cp = utf8_next(intro, pos);
            if (cp == 0) break;
            if (cp == '\r') continue;
            int adv = font_.get_glyph(cp, 32).advance_x;
            if (cur_w + adv > max_w && prev > line_start) { pos = prev; break; }
            cur_w += adv;
        }
        std::string line = intro.substr(line_start, pos - line_start);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty()) detail_intro_lines_.push_back(std::move(line));
    }
    dirty_ = true;
}

ShelfAction ShelfView::handle_event(const InputEvent& ev, BookItem& selected_book) {
    if (ev.type == EventType::Quit) return ShelfAction::Quit;

    // ---- Book Detail / Synopsis & TOC Overlay ----
    if (detail_open_) {
        const int W = view_w_;
        const int H = view_h_;
        const int intro_top = 708;
        const int intro_per_page = std::max(4, (H - intro_top - 84) / 48);
        const int max_intro_pages = std::max(1, static_cast<int>((detail_intro_lines_.size() + intro_per_page - 1) / intro_per_page));
        const int toc_per_page = std::max(6, (H - intro_top - 84) / 56);
        const int max_toc_pages = std::max(1, static_cast<int>((detail_chapters_.size() + toc_per_page - 1) / toc_per_page));

        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft || ev.type == EventType::SwipeUp) {
            if (detail_show_toc_) {
                if (detail_toc_page_ + 1 < max_toc_pages) { ++detail_toc_page_; dirty_ = true; }
            } else {
                if (detail_intro_page_ + 1 < max_intro_pages) { ++detail_intro_page_; dirty_ = true; }
            }
            return ShelfAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight || ev.type == EventType::SwipeDown) {
            if (detail_show_toc_) {
                if (detail_toc_page_ > 0) { --detail_toc_page_; dirty_ = true; }
                else { detail_show_toc_ = false; dirty_ = true; }
            } else {
                if (detail_intro_page_ > 0) { --detail_intro_page_; dirty_ = true; }
                else { detail_open_ = false; dirty_ = true; }
            }
            return ShelfAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < 114) {
                if (ev.x < 280) {
                    detail_open_ = false;
                    dirty_ = true;
                } else if (ev.x >= W - 40 - 168 - 20) {
                    toggle_book_pin(detail_shelf_book_.book_id);
                }
                return ShelfAction::None;
            }
            // Three side-by-side buttons (y: 496..584): [继续阅读] | [离线下载] | [查看目录 / 返回简介]
            if (ev.y >= 492 && ev.y <= 596 && ev.x >= 56 && ev.x <= W - 56) {
                int col = std::clamp((ev.x - 56) * 3 / std::max(1, W - 112), 0, 2);
                if (col == 0) {
                    detail_open_ = false;
                    selected_book = detail_shelf_book_;
                    return ShelfAction::OpenBook;
                } else if (col == 1) {
                    auto st = download_mgr_.status_for(detail_shelf_book_.book_id);
                    if (st.state == BookDownloadStatus::State::Downloading ||
                        st.state == BookDownloadStatus::State::Queued) {
                        download_mgr_.cancel_book(detail_shelf_book_.book_id);
                        dl_toast_ = "正在取消《" + detail_shelf_book_.title + "》下载...";
                        dl_toast_until_ = static_cast<int64_t>(std::time(nullptr)) + 4;
                    } else if (api_.is_book_offline(detail_shelf_book_.book_id)) {
                        dl_toast_ = "《" + detail_shelf_book_.title + "》已完整离线";
                        dl_toast_until_ = static_cast<int64_t>(std::time(nullptr)) + 4;
                    } else {
                        if (download_mgr_.enqueue(detail_shelf_book_, detail_chapters_, false)) {
                            dl_toast_ = "已开始后台离线《" + detail_shelf_book_.title + "》";
                            dl_toast_until_ = static_cast<int64_t>(std::time(nullptr)) + 4;
                        }
                    }
                    partial_refresh_next_ = true;
                    dirty_ = true;
                    return ShelfAction::None;
                } else {
                    detail_show_toc_ = !detail_show_toc_;
                    if (detail_show_toc_ && detail_chapters_.empty()) {
                        api_.fetch_chapters(detail_shelf_book_.book_id, detail_chapters_);
                        detail_toc_page_ = 0;
                    }
                    dirty_ = true;
                    return ShelfAction::None;
                }
            }
            // Bottom pager if content spans multiple pages
            int max_p = detail_show_toc_ ? max_toc_pages : max_intro_pages;
            if (max_p > 1 && ev.y > H - 96) {
                if (detail_show_toc_) {
                    if (ev.x < W / 2 && detail_toc_page_ > 0) { --detail_toc_page_; dirty_ = true; }
                    else if (ev.x >= W / 2 && detail_toc_page_ + 1 < max_toc_pages) { ++detail_toc_page_; dirty_ = true; }
                } else {
                    if (ev.x < W / 2 && detail_intro_page_ > 0) { --detail_intro_page_; dirty_ = true; }
                    else if (ev.x >= W / 2 && detail_intro_page_ + 1 < max_intro_pages) { ++detail_intro_page_; dirty_ = true; }
                }
                return ShelfAction::None;
            }
        }
        return ShelfAction::None;
    }

    if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
        if (page_ + 1 < total_pages()) {
            ++page_;
            dirty_ = true;
        }
        return ShelfAction::None;
    }
    if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
        if (page_ > 0) {
            --page_;
            dirty_ = true;
        }
        return ShelfAction::None;
    }
    // Long-press on any book cover opens Book Detail / Synopsis!
    if (ev.type == EventType::LongPress) {
        const int W = view_w_;
        const int H = view_h_;
        int cell_w = (W - kGridMargin * 2 - kColGap * (cols_ - 1)) / cols_;
        int cell_h = (H - kGridTop - 118) / rows_;
        if (ev.y >= kGridTop && ev.y < kGridTop + rows_ * cell_h) {
            int row = std::clamp((ev.y - kGridTop) / cell_h, 0, rows_ - 1);
            int col = std::clamp((ev.x - kGridMargin) / (cell_w + kColGap), 0, cols_ - 1);
            size_t idx = static_cast<size_t>(page_ * items_per_page() + row * cols_ + col);
            if (idx < books_.size()) {
                open_book_detail(books_[idx]);
            }
        }
        return ShelfAction::None;
    }
    if (ev.type == EventType::Tap) {
        const int W = view_w_;
        const int H = view_h_;
        // Top bar buttons (y < 110), right-aligned: [搜索] [我的] [刷新] [退出]
        int btn_quit_x    = W - 28 - 104;
        int btn_refresh_x = btn_quit_x - 12 - 116;
        int btn_me_x      = btn_refresh_x - 12 - 116;
        int btn_search_x  = btn_me_x - 12 - 116;
        if (ev.y < 110) {
            if (ev.x >= btn_search_x - 8 && ev.x < btn_me_x - 6) {
                return ShelfAction::OpenSearch;
            } else if (ev.x >= btn_me_x - 6 && ev.x < btn_refresh_x - 6) {
                return ShelfAction::OpenProfile;
            } else if (ev.x >= btn_refresh_x - 6 && ev.x < btn_quit_x - 6) {
                allow_mp_net_refresh_ = true;
                reload();
                if (status_msg_.find("-2012") != std::string::npos) return ShelfAction::NeedLogin;
            } else if (ev.x >= btn_quit_x - 6) {
                return ShelfAction::Quit;
            }
            return ShelfAction::None;
        }
        // Bottom pagination bar (y > H - 120)
        if (ev.y > H - 120) {
            if (ev.x < W / 3 && page_ > 0) { --page_; dirty_ = true; }
            else if (ev.x > (W * 2) / 3 && page_ + 1 < total_pages()) { ++page_; dirty_ = true; }
            return ShelfAction::None;
        }
        // Responsive cover grid hit-test (3x3 on 6"-6.8", 4x4 on 10.2" Scribe)
        int cell_w = (W - kGridMargin * 2 - kColGap * (cols_ - 1)) / cols_;
        int cell_h = (H - kGridTop - 118) / rows_;
        if (ev.y >= kGridTop && ev.y < kGridTop + rows_ * cell_h) {
            int row = std::clamp((ev.y - kGridTop) / cell_h, 0, rows_ - 1);
            int col = std::clamp((ev.x - kGridMargin) / (cell_w + kColGap), 0, cols_ - 1);
            size_t idx = static_cast<size_t>(page_ * items_per_page() + row * cols_ + col);
            if (idx < books_.size()) {
                selected_book = books_[idx];
                return ShelfAction::OpenBook;
            }
        }
    }
    return ShelfAction::None;
}

void ShelfView::render_book_detail(Canvas& canvas, Display& display, bool full_refresh) {
    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    font_.draw_text(canvas, 40, 74, "‹ 返回书架", 36, 0);
    std::string hdr = "书籍详情";
    int hw = font_.measure_width(hdr, 36, true);
    font_.draw_text(canvas, (W - hw) / 2, 74, hdr, 36, 0, true);

    // Top-right Pin / Unpin toggle button
    const int pin_btn_w = 168;
    const int pin_btn_h = 60;
    const int pin_btn_x = W - 40 - pin_btn_w;
    const int pin_btn_y = 28;
    if (detail_shelf_book_.is_top) {
        canvas.fill_rect(pin_btn_x, pin_btn_y, pin_btn_w, pin_btn_h, 0);
        const std::string plbl = "取消置顶";
        int plw = font_.measure_width(plbl, 28, true);
        font_.draw_text(canvas, pin_btn_x + (pin_btn_w - plw) / 2, pin_btn_y + 40, plbl, 28, 255, true);
    } else {
        canvas.stroke_rect(pin_btn_x, pin_btn_y, pin_btn_w, pin_btn_h, 2, 0);
        const std::string plbl = "置顶书架";
        int plw = font_.measure_width(plbl, 28, true);
        font_.draw_text(canvas, pin_btn_x + (pin_btn_w - plw) / 2, pin_btn_y + 40, plbl, 28, 0, true);
    }

    canvas.fill_rect(0, 114, W, 3, 0);

    // Cover (left) + metadata (right) — cache decoded HD cover in memory so progress redraws are instant!
    const int cov_x = 56, cov_y = 148, cov_w = 224, cov_h = 314;
    if (detail_info_.book.book_id.rfind("MP_", 0) == 0) {
        draw_mp_cover(canvas, detail_info_.book, cov_x, cov_y, cov_w, cov_h);
    } else {
        bool drew_cov = false;
        if (detail_cover_book_id_ == detail_info_.book.book_id &&
            detail_cover_cache_.width == cov_w && detail_cover_cache_.height == cov_h) {
            canvas.blit_gray(cov_x, cov_y, detail_cover_cache_.width, detail_cover_cache_.height,
                             detail_cover_cache_.pixels.data());
            drew_cov = true;
        } else if (!detail_info_.book.cover_url.empty()) {
            std::string cov_path = api_.cached_cover_path(detail_info_.book.book_id, true);
            if (cov_path.empty()) {
                api_.fetch_cover(detail_info_.book.book_id, detail_info_.book.cover_url, cov_path, true);
            }
            GrayImage gi;
            if (!cov_path.empty() && load_eink_image(cov_path, cov_w, cov_h, gi, ImageFitMode::Cover)) {
                canvas.blit_gray(cov_x, cov_y, gi.width, gi.height, gi.pixels.data());
                detail_cover_cache_ = std::move(gi);
                detail_cover_book_id_ = detail_info_.book.book_id;
                drew_cov = true;
            }
        }
        if (!drew_cov) {
            canvas.fill_rect(cov_x, cov_y, cov_w, cov_h, 236);
            font_.draw_text_clipped(canvas, cov_x + 18, cov_y + 166, cov_w - 36, detail_info_.book.title, 28, 50);
        }
    }
    canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 2, 40);
    if (detail_shelf_book_.is_top) {
        const std::string pin_lbl = "置顶";
        int pw = font_.measure_width(pin_lbl, 20, true);
        int pill_w = pw + 18;
        int pill_h = 30;
        int px = cov_x + cov_w - pill_w - 6;
        int py = cov_y + 6;
        canvas.fill_rect(px - 1, py - 1, pill_w + 2, pill_h + 2, 255);
        canvas.fill_rect(px, py, pill_w, pill_h, 0);
        font_.draw_text(canvas, px + 9, py + 22, pin_lbl, 20, 255, true);
    }

    int tx = cov_x + cov_w + 36;
    int tw_max = W - tx - 48;
    int ty = cov_y + 42;
    auto tlines = wrap_two_lines(detail_info_.book.title, font_, 38, tw_max);
    for (const auto& tl : tlines) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, tl, 38, 0, true);
        ty += 50;
    }
    ty += 6;
    if (!detail_info_.book.author.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "作者：" + detail_info_.book.author, 28, 35);
        ty += 42;
    }
    if (!detail_info_.category.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "分类：" + detail_info_.category, 26, 60);
        ty += 38;
    }
    if (!detail_info_.publisher.empty()) {
        std::string pub = "出版：" + detail_info_.publisher;
        if (!detail_info_.publish_time.empty()) pub += " · " + detail_info_.publish_time;
        font_.draw_text_clipped(canvas, tx, ty, tw_max, pub, 26, 60);
        ty += 38;
    }
    std::string meta2;
    if (detail_info_.word_count > 0) {
        char wbuf[32];
        if (detail_info_.word_count >= 10000) {
            std::snprintf(wbuf, sizeof(wbuf), "%.1f 万字", detail_info_.word_count / 10000.0);
        } else {
            std::snprintf(wbuf, sizeof(wbuf), "%d 字", detail_info_.word_count);
        }
        meta2 = wbuf;
    }
    if (detail_info_.rating_pct > 0) {
        if (!meta2.empty()) meta2 += " · ";
        meta2 += "推荐值 " + std::to_string(detail_info_.rating_pct) + "%";
        if (detail_info_.rating_count > 0) {
            char rbuf[32];
            if (detail_info_.rating_count >= 10000) {
                std::snprintf(rbuf, sizeof(rbuf), " (%.1f万人点评)", detail_info_.rating_count / 10000.0);
            } else {
                std::snprintf(rbuf, sizeof(rbuf), " (%d人点评)", detail_info_.rating_count);
            }
            meta2 += rbuf;
        }
    }
    if (!meta2.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, meta2, 25, 30);
        ty += 36;
    }
    if (detail_shelf_book_.reading_time_sec > 0) {
        int64_t mins = detail_shelf_book_.reading_time_sec / 60;
        std::string rtxt = "本书已读：";
        if (mins >= 60) {
            rtxt += std::to_string(mins / 60) + "小时" + std::to_string(mins % 60) + "分";
        } else {
            rtxt += std::to_string(std::max<int64_t>(1, mins)) + "分钟";
        }
        font_.draw_text_clipped(canvas, tx, ty, tw_max, rtxt, 25, 60);
    }

    // Three side-by-side action buttons: [ 继续阅读 ] | [ 离线下载 ] | [ 查看目录 ]
    const int btn_gap = 20;
    const int bw = (W - 112 - btn_gap * 2) / 3;
    const int by = 496, bh = 88;
    int bx1 = 56;
    canvas.fill_rect(bx1, by, bw, bh, 0);
    std::string blbl = (detail_shelf_book_.progress_pct > 0)
        ? ("继续阅读 " + std::to_string(detail_shelf_book_.progress_pct) + "%")
        : "开始阅读";
    int blw = font_.measure_width(blbl, 28, true);
    font_.draw_text(canvas, bx1 + std::max(8, (bw - blw) / 2), by + 55, blbl, 28, 255, true);

    int bx2 = bx1 + bw + btn_gap;
    auto dl_st = download_mgr_.status_for(detail_shelf_book_.book_id);
    bool is_off = api_.is_book_offline(detail_shelf_book_.book_id);
    std::string dl_lbl;
    if (dl_st.state == BookDownloadStatus::State::Downloading) {
        dl_lbl = (dl_st.total > 0)
            ? ("下载 " + std::to_string(dl_st.done) + "/" + std::to_string(dl_st.total))
            : "获取目录...";
    } else if (dl_st.state == BookDownloadStatus::State::Queued) {
        dl_lbl = "排队下载中";
    } else if (is_off) {
        dl_lbl = "已离线";
    } else {
        dl_lbl = "离线下载";
    }
    canvas.stroke_rect(bx2, by, bw, bh, 3, is_off ? 120 : 0);
    int dlw = font_.measure_width(dl_lbl, 28, true);
    font_.draw_text(canvas, bx2 + std::max(8, (bw - dlw) / 2), by + 55, dl_lbl, 28, is_off ? 90 : 0, true);

    int bx3 = bx2 + bw + btn_gap;
    canvas.stroke_rect(bx3, by, bw, bh, 3, 0);
    std::string tlbl = detail_show_toc_ ? "返回简介" : "查看目录";
    int tlw = font_.measure_width(tlbl, 28, true);
    font_.draw_text(canvas, bx3 + std::max(8, (bw - tlw) / 2), by + 55, tlbl, 28, 0, true);

    if (!dl_toast_.empty()) {
        font_.draw_text_clipped(canvas, 56, 608, W - 112, dl_toast_, 22, 60);
    }

    canvas.draw_hline(56, 616, W - 112, 180);
    std::string sec_hdr = detail_show_toc_
        ? ("本书目录 (" + std::to_string(detail_chapters_.size()) + " 章)")
        : "内容简介";
    font_.draw_text(canvas, 56, 662, sec_hdr, 34, 0, true);

    const int intro_top = 708;
    int cur_page = 0, max_pages = 1;
    if (detail_show_toc_) {
        const int toc_per_page = std::max(6, (H - intro_top - 84) / 56);
        max_pages = std::max(1, static_cast<int>((detail_chapters_.size() + toc_per_page - 1) / toc_per_page));
        detail_toc_page_ = std::clamp(detail_toc_page_, 0, max_pages - 1);
        cur_page = detail_toc_page_;
        if (detail_chapters_.empty()) {
            font_.draw_text(canvas, 56, intro_top + 20, "暂无目录数据（离线未缓存目录）", 28, 100);
        } else {
            size_t start = static_cast<size_t>(detail_toc_page_ * toc_per_page);
            size_t end = std::min(detail_chapters_.size(), start + static_cast<size_t>(toc_per_page));
            int iy = intro_top;
            for (size_t i = start; i < end; ++i) {
                const auto& ch = detail_chapters_[i];
                int indent = (ch.level > 1) ? 28 : 0;
                font_.draw_text_clipped(canvas, 56 + indent, iy, W - 112 - indent, ch.title, 28, ch.level > 1 ? 65 : 15);
                if (i + 1 < end) canvas.draw_hline(56, iy + 18, W - 112, 225);
                iy += 56;
            }
        }
    } else {
        const int intro_per_page = std::max(4, (H - intro_top - 84) / 48);
        max_pages = std::max(1, static_cast<int>((detail_intro_lines_.size() + intro_per_page - 1) / intro_per_page));
        detail_intro_page_ = std::clamp(detail_intro_page_, 0, max_pages - 1);
        cur_page = detail_intro_page_;
        size_t start = static_cast<size_t>(detail_intro_page_ * intro_per_page);
        size_t end = std::min(detail_intro_lines_.size(), start + static_cast<size_t>(intro_per_page));
        int iy = intro_top;
        for (size_t i = start; i < end; ++i) {
            font_.draw_text(canvas, 56, iy, detail_intro_lines_[i], 32, 30);
            iy += 48;
        }
    }

    if (max_pages > 1) {
        canvas.draw_hline(56, H - 86, W - 112, 200);
        std::string pinfo = std::to_string(cur_page + 1) + " / " + std::to_string(max_pages);
        int pw = font_.measure_width(pinfo, 26);
        font_.draw_text(canvas, (W - pw) / 2, H - 34, pinfo, 26, 60);
        if (cur_page > 0) font_.draw_text(canvas, 56, H - 34, "‹ 上一页", 28, 0);
        if (cur_page + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 28);
            font_.draw_text(canvas, W - 56 - nw, H - 34, "下一页 ›", 28, 0);
        }
    }

    partial_refresh_next_ = false;
    display.present(canvas.data(), full_refresh ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
}

void ShelfView::render(Canvas& canvas, Display& display, bool full_refresh) {
    if (!dirty_ && !full_refresh) return;
    dirty_ = false;

    const int W = canvas.width();
    const int H = canvas.height();
    view_w_ = W;
    view_h_ = H;

    if (detail_open_) {
        render_book_detail(canvas, display, full_refresh);
        return;
    }
    cols_ = (W >= 1600) ? 4 : 3;
    rows_ = (H >= 2000) ? 4 : 3;
    const int cell_w = (W - kGridMargin * 2 - kColGap * (cols_ - 1)) / cols_;
    const int cell_h = (H - kGridTop - 118) / rows_;
    const int cover_h = std::max(180, cell_h - 130);
    const int cover_w = std::min(cell_w - 24, static_cast<int>(cover_h * 0.78f));
    canvas.clear(255);

    // Top bar: bold pure-black E-Ink header (right-aligned action buttons adapt to any width)
    font_.draw_text(canvas, 44, 74, "微信读书", 42, 0, true);
    std::string sub = "书架·" + std::to_string(books_.size()) + "本";
    font_.draw_text(canvas, 224, 72, sub, 24, 40);

    std::time_t now = std::time(nullptr);
    std::tm tmb{};
    localtime_r(&now, &tmb);
    char tbuf[16];
    std::strftime(tbuf, sizeof(tbuf), "%H:%M", &tmb);
    std::string sys_info = std::string(tbuf);
    int bat = display.get_battery_percent();
    if (bat >= 0) sys_info += " " + std::to_string(bat) + "%";
    font_.draw_text(canvas, 392, 72, sys_info, 22, 40);

    auto draw_top_btn = [&](int x, int w, const char* lbl) {
        canvas.stroke_rect(x, 28, w, 60, 2, 0);
        int lw = font_.measure_width(lbl, 28);
        font_.draw_text(canvas, x + (w - lw) / 2, 68, lbl, 28, 0);
    };
    int btn_quit_x    = W - 28 - 104;
    int btn_refresh_x = btn_quit_x - 12 - 116;
    int btn_me_x      = btn_refresh_x - 12 - 116;
    int btn_search_x  = btn_me_x - 12 - 116;
    draw_top_btn(btn_search_x,  116, "搜索");
    draw_top_btn(btn_me_x,      116, "我的");
    draw_top_btn(btn_refresh_x, 116, "刷新");
    draw_top_btn(btn_quit_x,    104, "退出");

    canvas.fill_rect(0, 108, W, 3, 0);

    if (!status_msg_.empty()) {
        font_.draw_text_clipped(canvas, 60, 220, W - 120, "加载失败: " + status_msg_, 28, 40);
    } else if (books_.empty()) {
        font_.draw_text(canvas, 60, 220, "书架暂无书籍，请点击右上角刷新", 28, 80);
    } else {
        int per = items_per_page();
        size_t start = static_cast<size_t>(page_ * per);
        size_t end = std::min(books_.size(), start + per);

        for (size_t i = start; i < end; ++i) {
            int slot = static_cast<int>(i - start);
            int row = slot / cols_;
            int col = slot % cols_;
            int cell_x = kGridMargin + col * (cell_w + kColGap);
            int cell_y = kGridTop + row * cell_h;
            const BookItem& b = books_[i];

            int cx = cell_x + (cell_w - cover_w) / 2;
            int cy = cell_y + 12;

            // Subtle E-Ink drop shadow behind cover
            canvas.fill_rect(cx + 5, cy + 5, cover_w, cover_h, 210);
            canvas.fill_rect(cx, cy, cover_w, cover_h, 248);

            const bool is_mp = (b.book_id.rfind("MP_", 0) == 0);
            if (is_mp) {
                draw_mp_cover(canvas, b, cx, cy, cover_w, cover_h);
            } else {
                // Load and draw full-bleed 16-level dithered E-Ink cover (in-memory cached for instant redraws)
                bool drew_cover = false;
                auto cit = cover_cache_.find(b.book_id);
                if (cit != cover_cache_.end() && cit->second.width == cover_w && cit->second.height == cover_h) {
                    canvas.blit_gray(cx, cy, cit->second.width, cit->second.height, cit->second.pixels.data());
                    drew_cover = true;
                } else {
                    std::string cover_path;
                    GrayImage gi;
                    if (api_.fetch_cover(b.book_id, b.cover_url, cover_path) &&
                        load_eink_image(cover_path, cover_w, cover_h, gi, ImageFitMode::Cover)) {
                        canvas.blit_gray(cx, cy, gi.width, gi.height, gi.pixels.data());
                        if (cover_cache_.size() >= 36) cover_cache_.clear();
                        cover_cache_[b.book_id] = std::move(gi);
                        drew_cover = true;
                    }
                }

                if (!drew_cover) {
                    // Elegant minimalist fallback cover with book title
                    canvas.draw_vline(cx + 16, cy + 2, cover_h - 4, 170);
                    font_.draw_text_clipped(canvas, cx + 28, cy + cover_h / 2 - 14, cover_w - 42, b.title, 26, 20);
                    font_.draw_text_clipped(canvas, cx + 28, cy + cover_h / 2 + 26, cover_w - 42, b.author, 20, 100);
                }
            }

            // Crisp cover frame border
            canvas.stroke_rect(cx, cy, cover_w, cover_h, 2, 30);

            // Pinned badge in top-right corner of cover (high-contrast white-outlined black pill)
            int pin_pill_w = 0;
            if (b.is_top) {
                const std::string pin_lbl = "置顶";
                int pw = font_.measure_width(pin_lbl, 20, true);
                pin_pill_w = pw + 18;
                int pill_h = 30;
                int px = cx + cover_w - pin_pill_w - 6;
                int py = cy + 6;
                canvas.fill_rect(px - 1, py - 1, pin_pill_w + 2, pill_h + 2, 255);
                canvas.fill_rect(px, py, pin_pill_w, pill_h, 0);
                font_.draw_text(canvas, px + 9, py + 22, pin_lbl, 20, 255, true);
            }

            // Offline / live background download badge in top-left corner of cover
            auto dl_st = download_mgr_.status_for(b.book_id);
            std::string dl_badge;
            if (dl_st.state == BookDownloadStatus::State::Downloading) {
                dl_badge = (dl_st.total > 0)
                    ? ("下载 " + std::to_string(dl_st.done) + "/" + std::to_string(dl_st.total))
                    : "下载中...";
            } else if (dl_st.state == BookDownloadStatus::State::Queued) {
                dl_badge = "排队中";
            } else if (api_.is_book_offline(b.book_id)) {
                dl_badge = "已下载";
            }
            if (!dl_badge.empty()) {
                int bw = font_.measure_width(dl_badge, 20);
                int max_dl_w = b.is_top ? std::max(40, cover_w - pin_pill_w - 18) : (cover_w - 12);
                int pill_w = std::min(max_dl_w, bw + 16);
                int pill_h = 30;
                canvas.fill_rect(cx + 6, cy + 6, pill_w, pill_h, 0);
                font_.draw_text_clipped(canvas, cx + 14, cy + 28, pill_w - 12, dl_badge, 20, 255);
            }

            // Reading progress pill in bottom-right corner of cover (official WeRead E-Ink style)
            if (b.progress_pct > 0) {
                std::string ptxt = (b.progress_pct >= 100) ? "已读完" : (std::to_string(b.progress_pct) + "%");
                int pw = font_.measure_width(ptxt, 20);
                int pill_w = pw + 18;
                int pill_h = 30;
                int px = cx + cover_w - pill_w - 6;
                int py = cy + cover_h - pill_h - 6;
                canvas.fill_rect(px, py, pill_w, pill_h, 0);
                font_.draw_text(canvas, px + 9, py + 22, ptxt, 20, 255);
            }

            // Book title (bold pure-black 30px, up to 2 crisp wrapped lines) & dark author below cover
            int title_y = cy + cover_h + 38;
            auto tlines = wrap_two_lines(b.title, font_, 30, cell_w);
            for (size_t li = 0; li < tlines.size() && li < 2; ++li) {
                int tw = font_.measure_width(tlines[li], 30);
                int tx = (tw < cell_w) ? (cell_x + (cell_w - tw) / 2) : cell_x;
                font_.draw_text_clipped(canvas, tx, title_y + static_cast<int>(li) * 36, cell_w, tlines[li], 30, 0);
            }

            if (!b.author.empty() && !is_mp) {
                int ay = title_y + static_cast<int>(tlines.size()) * 36;
                int aw = font_.measure_width(b.author, 22);
                int ax = (aw < cell_w) ? (cell_x + (cell_w - aw) / 2) : cell_x;
                font_.draw_text_clipped(canvas, ax, ay, cell_w, b.author, 22, 60);
            }
        }
    }

    // Bottom clean pagination bar (plus live background download banner / long-press hint)
    canvas.draw_hline(0, H - 108, W, 120);
    auto dl_sum = download_mgr_.active_summary();
    std::string footer_hint;
    if (!dl_toast_.empty()) {
        footer_hint = dl_toast_;
    } else if (dl_sum.active) {
        footer_hint = "后台下载：《" + dl_sum.title + "》";
        if (dl_sum.total > 0) {
            footer_hint += " " + std::to_string(dl_sum.done) + "/" + std::to_string(dl_sum.total);
        } else {
            footer_hint += " 获取目录中...";
        }
        if (dl_sum.queued_count > 0) {
            footer_hint += " (+" + std::to_string(dl_sum.queued_count) + "本排队)";
        }
    } else {
        footer_hint = "提示：长按书籍封面可查看简介、置顶与离线下载";
    }
    int fhw = font_.measure_width(footer_hint, 22);
    font_.draw_text_clipped(canvas, std::max(40, (W - fhw) / 2), H - 76, W - 80, footer_hint, 22,
                            (dl_sum.active || !dl_toast_.empty()) ? 0 : 100);

    int pages_cnt = total_pages();
    std::string pinfo = "第 " + std::to_string(page_ + 1) + " / " + std::to_string(pages_cnt) + " 页";
    int pw = font_.measure_width(pinfo, 28);
    font_.draw_text(canvas, (W - pw) / 2, H - 30, pinfo, 28, 0);

    if (page_ > 0) {
        font_.draw_text(canvas, 56, H - 30, "‹ 上一页", 28, 0);
    }
    if (page_ + 1 < pages_cnt) {
        int nw = font_.measure_width("下一页 ›", 28);
        font_.draw_text(canvas, W - 56 - nw, H - 30, "下一页 ›", 28, 0);
    }

    allow_mp_net_refresh_ = false;

    // Use QualityPartial for background download progress ticks so covers don't flash black!
    bool do_partial = partial_refresh_next_ && !full_refresh;
    partial_refresh_next_ = false;
    display.present(canvas.data(), do_partial ? RefreshMode::QualityPartial : RefreshMode::FullFlash);
}

} // namespace wr
