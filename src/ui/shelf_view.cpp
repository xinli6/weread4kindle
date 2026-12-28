#include "ui/shelf_view.hpp"
#include "render/image.hpp"
#include <algorithm>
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
} // namespace

ShelfView::ShelfView(WeReadApi& api, FontEngine& font)
    : api_(api), font_(font) {}

void ShelfView::enter(bool prefer_cache) {
    page_ = 0;
    reload(prefer_cache);
}

void ShelfView::resume() {
    dirty_ = true;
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
            BookItem item = std::move(books_[i]);
            item.read_update_time = now;
            if (i > 0) {
                books_.erase(books_.begin() + static_cast<ptrdiff_t>(i));
                books_.insert(books_.begin(), std::move(item));
            } else {
                books_[0] = std::move(item);
            }
            page_ = 0;
            dirty_ = true;
            return;
        }
    }
    dirty_ = true;
}

void ShelfView::clear_state() {
    books_.clear();
    cover_cache_.clear();
    page_ = 0;
    status_msg_.clear();
    dirty_ = true;
}

void ShelfView::reload(bool prefer_cache) {
    status_msg_.clear();
    std::string err;
    if (!api_.fetch_bookshelf(books_, &err, prefer_cache)) {
        status_msg_ = err;
    }
    dirty_ = true;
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
                if (ev.x < 280) { detail_open_ = false; dirty_ = true; }
                return ShelfAction::None;
            }
            // Side-by-side buttons (y: 496..584): left [继续阅读], right [查看目录 / 返回简介]
            if (ev.y >= 492 && ev.y <= 596 && ev.x >= 56 && ev.x <= W - 56) {
                if (ev.x < W / 2) {
                    detail_open_ = false;
                    selected_book = detail_shelf_book_;
                    return ShelfAction::OpenBook;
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
    canvas.fill_rect(0, 114, W, 3, 0);

    // Cover (left) + metadata (right)
    const int cov_x = 56, cov_y = 148, cov_w = 224, cov_h = 314;
    bool drew_cov = false;
    if (!detail_info_.book.cover_url.empty()) {
        std::string cov_path = api_.cached_cover_path(detail_info_.book.book_id, true);
        if (cov_path.empty()) {
            api_.fetch_cover(detail_info_.book.book_id, detail_info_.book.cover_url, cov_path, true);
        }
        GrayImage gi;
        if (!cov_path.empty() && load_eink_image(cov_path, cov_w, cov_h, gi, ImageFitMode::Cover)) {
            canvas.blit_gray(cov_x, cov_y, gi.width, gi.height, gi.pixels.data());
            drew_cov = true;
        }
    }
    if (!drew_cov) {
        canvas.fill_rect(cov_x, cov_y, cov_w, cov_h, 236);
        font_.draw_text_clipped(canvas, cov_x + 18, cov_y + 166, cov_w - 36, detail_info_.book.title, 28, 50);
    }
    canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 2, 40);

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

    // Two side-by-side action buttons: [ 继续阅读 / 开始阅读 ]  |  [ 查看目录 / 返回简介 ]
    const int btn_gap = 28;
    const int bw = (W - 112 - btn_gap) / 2;
    const int by = 496, bh = 88;
    int bx1 = 56;
    canvas.fill_rect(bx1, by, bw, bh, 0);
    std::string blbl = (detail_shelf_book_.progress_pct > 0)
        ? ("继续阅读 (" + std::to_string(detail_shelf_book_.progress_pct) + "%)")
        : "开始阅读";
    int blw = font_.measure_width(blbl, 32, true);
    font_.draw_text(canvas, bx1 + (bw - blw) / 2, by + 56, blbl, 32, 255, true);

    int bx2 = bx1 + bw + btn_gap;
    canvas.stroke_rect(bx2, by, bw, bh, 3, 0);
    std::string tlbl = detail_show_toc_ ? "返回简介" : "查看目录";
    int tlw = font_.measure_width(tlbl, 32, true);
    font_.draw_text(canvas, bx2 + (bw - tlw) / 2, by + 56, tlbl, 32, 0, true);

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

            // Crisp cover frame border
            canvas.stroke_rect(cx, cy, cover_w, cover_h, 2, 30);

            // Offline downloaded badge in top-left corner of cover
            if (api_.is_book_offline(b.book_id)) {
                const std::string dl_badge = "已下载";
                int bw = font_.measure_width(dl_badge, 20);
                int pill_w = bw + 16;
                int pill_h = 30;
                canvas.fill_rect(cx + 6, cy + 6, pill_w, pill_h, 0);
                font_.draw_text(canvas, cx + 14, cy + 28, dl_badge, 20, 255);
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

            if (!b.author.empty()) {
                int ay = title_y + static_cast<int>(tlines.size()) * 36;
                int aw = font_.measure_width(b.author, 22);
                int ax = (aw < cell_w) ? (cell_x + (cell_w - aw) / 2) : cell_x;
                font_.draw_text_clipped(canvas, ax, ay, cell_w, b.author, 22, 60);
            }
        }
    }

    // Bottom clean pagination bar (pure black, larger)
    canvas.draw_hline(0, H - 108, W, 120);
    int pages_cnt = total_pages();
    std::string pinfo = "第 " + std::to_string(page_ + 1) + " / " + std::to_string(pages_cnt) + " 页";
    int pw = font_.measure_width(pinfo, 28);
    font_.draw_text(canvas, (W - pw) / 2, H - 42, pinfo, 28, 0);

    if (page_ > 0) {
        font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 28, 0);
    }
    if (page_ + 1 < pages_cnt) {
        int nw = font_.measure_width("下一页 ›", 28);
        font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 28, 0);
    }

    // Use GC16 full refresh for cover pages so 16-level grayscale cover art looks crisp
    display.present(canvas.data(), RefreshMode::FullFlash);
}

} // namespace wr
