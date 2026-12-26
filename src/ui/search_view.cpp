#include "ui/search_view.hpp"
#include "render/image.hpp"
#include <algorithm>
#include <array>

namespace wr {

namespace {

const std::vector<std::string> kFallbackHotKeywords = {
    "三体", "反脆弱", "枪炮、病菌与钢铁", "置身事内", "活着", "红楼梦"
};

const char* kRow0[10] = {"q","w","e","r","t","y","u","i","o","p"};
const char* kRow1[9]  = {"a","s","d","f","g","h","j","k","l"};
const char* kRow2[7]  = {"z","x","c","v","b","n","m"};

} // namespace

SearchView::SearchView(WeReadApi& api, FontEngine& font, PinyinEngine& pinyin)
    : api_(api), font_(font), pinyin_(pinyin) {}

void SearchView::enter() {
    query_text_.clear();
    raw_pinyin_.clear();
    seg_pinyin_.clear();
    candidates_.clear();
    cand_offset_ = 0;
    results_.clear();
    result_page_ = 0;
    status_msg_.clear();
    shift_on_ = false;
    kb_visible_ = true;
    shelf_modified_ = false;
    dirty_ = true;
    fast_kb_refresh_ = false;
    if (!hot_loaded_) {
        hot_loaded_ = true;
        std::vector<std::string> live_hot;
        if (api_.fetch_hot_search(live_hot) && !live_hot.empty()) {
            hot_keywords_ = std::move(live_hot);
        } else {
            hot_keywords_ = kFallbackHotKeywords;
        }
    }
}

void SearchView::pop_last_utf8_char(std::string& s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    s.erase(i);
}

void SearchView::update_pinyin() {
    cand_offset_ = 0;
    if (chinese_mode_ && !raw_pinyin_.empty()) {
        pinyin_.query(raw_pinyin_, seg_pinyin_, candidates_, 48);
    } else {
        seg_pinyin_.clear();
        candidates_.clear();
    }
}

void SearchView::run_search() {
    if (!raw_pinyin_.empty()) {
        if (chinese_mode_ && !candidates_.empty()) {
            query_text_ += candidates_[0];
        } else {
            query_text_ += raw_pinyin_;
        }
        raw_pinyin_.clear();
        seg_pinyin_.clear();
        candidates_.clear();
    }
    if (query_text_.empty()) return;

    status_msg_.clear();
    result_page_ = 0;
    std::string err;
    if (!api_.search_books(query_text_, results_, &err)) {
        status_msg_ = err;
    } else if (results_.empty()) {
        status_msg_ = "未找到相关书籍";
    } else {
        kb_visible_ = false; // Collapse keyboard so user can browse results cleanly
    }
    dirty_ = true;
    fast_kb_refresh_ = false;
}

void SearchView::handle_keyboard_tap(int x, int y) {
    const int W = view_w_;
    const int H = view_h_;
    const int kKbTop = H - 628;

    // 1. Candidate bar (kKbTop .. kKbTop + 104, 6 numbered candidates per page)
    if (y >= kKbTop && y < kKbTop + 104) {
        if (candidates_.empty()) return;
        if (x < 48) {
            cand_offset_ = std::max(0, cand_offset_ - 6);
            dirty_ = true; fast_kb_refresh_ = true;
            return;
        }
        if (x > W - 48) {
            if (cand_offset_ + 6 < static_cast<int>(candidates_.size())) {
                cand_offset_ += 6;
                dirty_ = true; fast_kb_refresh_ = true;
            }
            return;
        }
        int slot = (x - 48) * 6 / std::max(1, W - 96);
        int idx = cand_offset_ + std::clamp(slot, 0, 5);
        if (idx < static_cast<int>(candidates_.size())) {
            query_text_ += candidates_[static_cast<size_t>(idx)];
            raw_pinyin_.clear();
            seg_pinyin_.clear();
            candidates_.clear();
            dirty_ = true; fast_kb_refresh_ = true;
        }
        return;
    }

    // 2. QWERTY rows (kKbTop + 108 .. kKbTop + 494, 3 rows x 128px)
    if (y >= kKbTop + 108 && y < kKbTop + 494) {
        auto push_letter = [&](char c) {
            if (chinese_mode_) {
                raw_pinyin_.push_back(c);
                update_pinyin();
            } else {
                if (shift_on_ && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                query_text_.push_back(c);
            }
        };
        int row = (y - (kKbTop + 108)) / 128;
        if (row == 0) {
            int col = std::clamp((x - 16) * 10 / (W - 32), 0, 9);
            push_letter(kRow0[col][0]);
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (row == 1) {
            int col = std::clamp((x - 56) * 9 / (W - 112), 0, 8);
            push_letter(kRow1[col][0]);
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (row == 2) {
            // Row 2: [大写] + 7 letters (z..m) + [退格]
            int side_w = (W - 32 - 8 * 8) * 14 / 100;
            int left_end = 16 + side_w + 4;
            int right_start = W - 16 - side_w - 4;
            if (x < left_end) {
                // Shift / 大写 key: if in Chinese mode, switch directly to English uppercase
                if (chinese_mode_) {
                    if (!raw_pinyin_.empty()) { query_text_ += raw_pinyin_; raw_pinyin_.clear(); }
                    chinese_mode_ = false;
                    shift_on_ = true;
                    update_pinyin();
                } else {
                    shift_on_ = !shift_on_;
                }
            } else if (x >= right_start) {
                // Backspace
                if (!raw_pinyin_.empty()) {
                    raw_pinyin_.pop_back();
                    update_pinyin();
                } else {
                    pop_last_utf8_char(query_text_);
                }
            } else {
                int mid_w = std::max(1, right_start - left_end);
                int col = std::clamp((x - left_end) * 7 / mid_w, 0, 6);
                push_letter(kRow2[col][0]);
            }
            dirty_ = true; fast_kb_refresh_ = true;
        }
        return;
    }

    // 3. Bottom action row (kKbTop + 494 .. H): [中/英] [清空] [空格] [收起] [搜索]
    if (y >= kKbTop + 494) {
        if (x < W * 18 / 100) {
            if (!raw_pinyin_.empty()) { query_text_ += raw_pinyin_; raw_pinyin_.clear(); }
            chinese_mode_ = !chinese_mode_;
            if (chinese_mode_) shift_on_ = false;
            update_pinyin();
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (x < W * 33 / 100) {
            query_text_.clear();
            raw_pinyin_.clear();
            update_pinyin();
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (x < W * 63 / 100) {
            if (chinese_mode_ && !candidates_.empty()) {
                query_text_ += candidates_[0];
                raw_pinyin_.clear();
                update_pinyin();
            } else {
                query_text_.push_back(' ');
            }
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (x < W * 79 / 100) {
            kb_visible_ = false;
            dirty_ = true; fast_kb_refresh_ = false;
        } else {
            run_search();
        }
    }
}

SearchAction SearchView::handle_event(const InputEvent& ev, BookItem& selected_book) {
    if (ev.type == EventType::Quit) return SearchAction::Quit;

    const int W = view_w_;
    const int H = view_h_;
    const int kb_top = H - 628;
    int per_page = kb_visible_ ? std::max(2, (kb_top - 130) / 170) : std::max(4, (H - 240) / 170);
    int max_pages = std::max(1, static_cast<int>((results_.size() + per_page - 1) / per_page));

    if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
        if (result_page_ + 1 < max_pages) { ++result_page_; dirty_ = true; fast_kb_refresh_ = false; }
        return SearchAction::None;
    }
    if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
        if (result_page_ > 0) { --result_page_; dirty_ = true; fast_kb_refresh_ = false; }
        return SearchAction::None;
    }
    if (ev.type == EventType::MenuToggle) {
        kb_visible_ = !kb_visible_;
        dirty_ = true; fast_kb_refresh_ = false;
        return SearchAction::None;
    }

    if (ev.type == EventType::Tap) {
        // Top search bar (y < 116)
        if (ev.y < 116) {
            if (ev.x < 196) return SearchAction::BackToShelf;
            if (ev.x > W - 192) { run_search(); return SearchAction::None; }
            if (!kb_visible_) { kb_visible_ = true; dirty_ = true; fast_kb_refresh_ = false; }
            return SearchAction::None;
        }

        // Keyboard area when visible
        if (kb_visible_ && ev.y >= kb_top) {
            handle_keyboard_tap(ev.x, ev.y);
            return SearchAction::None;
        }

        // Bottom pager when keyboard hidden
        if (!kb_visible_ && ev.y > H - 118) {
            if (ev.x < W / 3 && result_page_ > 0) { --result_page_; dirty_ = true; fast_kb_refresh_ = false; }
            else if (ev.x > (W * 2) / 3 && result_page_ + 1 < max_pages) { ++result_page_; dirty_ = true; fast_kb_refresh_ = false; }
            else if (ev.x >= W / 3 && ev.x <= (W * 2) / 3) { kb_visible_ = true; dirty_ = true; fast_kb_refresh_ = false; }
            return SearchAction::None;
        }

        // Empty state -> hot search chips (y: 204..420, 2 rows x 108px)
        if (results_.empty() && ev.y >= 200 && ev.y < 430) {
            int row = (ev.y - 200) / 108;
            int col = std::clamp((ev.x - 48) * 3 / (W - 96), 0, 2);
            size_t idx = static_cast<size_t>(row * 3 + col);
            if (idx < hot_keywords_.size()) {
                query_text_ = hot_keywords_[idx];
                raw_pinyin_.clear();
                update_pinyin();
                run_search();
            }
            return SearchAction::None;
        }

        // Search result rows (start at y=126, height 170px)
        if (!results_.empty() && ev.y >= 126) {
            int row = (ev.y - 126) / 170;
            if (row >= 0 && row < per_page) {
                size_t idx = static_cast<size_t>(result_page_ * per_page + row);
                if (idx < results_.size()) {
                    auto& sr = results_[idx];
                    // Right side button: [+ 书架]
                    if (ev.x > W - 260) {
                        if (!sr.on_shelf) {
                            std::string err;
                            if (api_.add_to_shelf(sr.book.book_id, &err)) {
                                sr.on_shelf = true;
                                shelf_modified_ = true;
                                status_msg_ = "已加入书架: " + sr.book.title;
                            } else {
                                status_msg_ = err;
                            }
                            dirty_ = true; fast_kb_refresh_ = false;
                        }
                        return SearchAction::None;
                    }
                    selected_book = sr.book;
                    return SearchAction::OpenBook;
                }
            }
        }
    }
    return SearchAction::None;
}

void SearchView::render(Canvas& canvas, Display& display, bool force_full) {
    if (!dirty_ && !force_full) return;
    dirty_ = false;

    const int W = canvas.width();
    const int H = canvas.height();
    view_w_ = W;
    view_h_ = H;
    const int kb_top = H - 628;
    canvas.clear(255);

    // Top search bar (responsive width)
    font_.draw_text(canvas, 40, 74, "‹ 书架", 36, 0);
    int btn_w = 146;
    int btn_x = W - 40 - btn_w;
    int box_w = btn_x - 200 - 18;
    canvas.stroke_rect(200, 22, box_w, 72, 2, 0);
    std::string display_q = query_text_;
    if (!raw_pinyin_.empty()) display_q += (display_q.empty() ? "" : " ") + raw_pinyin_;
    if (display_q.empty()) {
        font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "输入书名或作者（全拼/简拼）", 30, 95);
    } else {
        font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
    }

    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int sw = font_.measure_width("搜索", 34);
    font_.draw_text(canvas, btn_x + (btn_w - sw) / 2, 72, "搜索", 34, 255);
    canvas.fill_rect(0, 114, W, 3, 0);

    int per_page = kb_visible_ ? std::max(2, (kb_top - 130) / 170) : std::max(4, (H - 240) / 170);
    if (results_.empty()) {
        font_.draw_text(canvas, 48, 178, "热门搜索", 32, 30);
        int chip_w = (W - 96 - 40) / 3;
        size_t n_hot = std::min<size_t>(6, hot_keywords_.size());
        for (size_t i = 0; i < n_hot; ++i) {
            int r = static_cast<int>(i / 3);
            int c = static_cast<int>(i % 3);
            int cx = 48 + c * (chip_w + 20);
            int cy = 208 + r * 108;
            canvas.stroke_rect(cx, cy, chip_w, 84, 2, 40);
            int kw = font_.measure_width(hot_keywords_[i], 32);
            font_.draw_text_clipped(canvas, cx + std::max(10, (chip_w - kw) / 2), cy + 54, chip_w - 20,
                                    hot_keywords_[i], 32, 0);
        }
        if (!status_msg_.empty()) {
            font_.draw_text_clipped(canvas, 48, 468, W - 96, status_msg_, 32, 30);
        }
    } else {
        size_t start = static_cast<size_t>(result_page_ * per_page);
        size_t end = std::min(results_.size(), start + per_page);
        for (size_t i = start; i < end; ++i) {
            int row = static_cast<int>(i - start);
            int top = 126 + row * 170;
            const auto& sr = results_[i];

            // Book cover thumbnail on left (96x136)
            const int cov_x = 40;
            const int cov_y = top + 16;
            const int cov_w = 96;
            const int cov_h = 136;
            bool drew_cov = false;
            if (!sr.book.cover_url.empty()) {
                std::string cov_path;
                if (api_.fetch_cover(sr.book.book_id, sr.book.cover_url, cov_path, false)) {
                    GrayImage gi;
                    if (load_eink_image(cov_path, cov_w, cov_h, gi, ImageFitMode::Cover)) {
                        canvas.blit_gray(cov_x, cov_y, gi.width, gi.height, gi.pixels.data());
                        drew_cov = true;
                    }
                }
            }
            if (!drew_cov) {
                canvas.fill_rect(cov_x, cov_y, cov_w, cov_h, 240);
                font_.draw_text_clipped(canvas, cov_x + 12, cov_y + 78, cov_w - 24, sr.book.title, 24, 60);
            }
            canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 1, 140);

            int tx = cov_x + cov_w + 20;
            int text_max_w = std::max(160, W - tx - 240);
            font_.draw_text_clipped(canvas, tx, top + 52, text_max_w, sr.book.title, 38, 0);
            font_.draw_text_clipped(canvas, tx, top + 96, text_max_w, sr.book.author, 28, 35);
            if (!sr.intro.empty()) {
                font_.draw_text_clipped(canvas, tx, top + 136, text_max_w, sr.intro, 26, 55);
            }

            // [+ 书架] / [已在书架] button
            int bx = W - 220, by = top + 46, bw = 172, bh = 66;
            if (sr.on_shelf) {
                canvas.stroke_rect(bx, by, bw, bh, 2, 120);
                int lw = font_.measure_width("已在书架", 28);
                font_.draw_text(canvas, bx + (bw - lw) / 2, by + 44, "已在书架", 28, 90);
            } else {
                canvas.fill_rect(bx, by, bw, bh, 0);
                int lw = font_.measure_width("+ 书架", 28);
                font_.draw_text(canvas, bx + (bw - lw) / 2, by + 44, "+ 书架", 28, 255);
            }
            canvas.draw_hline(48, top + 166, W - 96, 200);
        }
        if (!status_msg_.empty()) {
            int ty = kb_visible_ ? (kb_top - 60) : (H - 166);
            canvas.fill_rect(48, ty, W - 96, 48, 232);
            canvas.stroke_rect(48, ty, W - 96, 48, 2, 0);
            font_.draw_text_clipped(canvas, 68, ty + 35, W - 136, status_msg_, 26, 0);
        }
    }

    if (kb_visible_) {
        render_keyboard(canvas);
    } else {
        canvas.draw_hline(0, H - 110, W, 140);
        int max_pages = std::max(1, static_cast<int>((results_.size() + per_page - 1) / per_page));
        std::string mid = "键盘  ·  " + std::to_string(result_page_ + 1) + "/" + std::to_string(max_pages);
        int mw = font_.measure_width(mid, 32);
        font_.draw_text(canvas, (W - mw) / 2, H - 42, mid, 32, 0);
        if (result_page_ > 0) font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 32, 0);
        if (result_page_ + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 32);
            font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 32, 0);
        }
    }

    RefreshMode mode = force_full ? RefreshMode::FullFlash : RefreshMode::QualityPartial;
    fast_kb_refresh_ = false;
    display.present(canvas.data(), mode);
}

void SearchView::render_keyboard(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 628;

    canvas.fill_rect(0, top, W, H - top, 240);
    canvas.fill_rect(0, top, W, 3, 0);

    // Candidate bar (top + 3 .. top + 99, 6 large numbered candidates per page, no black highlight)
    canvas.fill_rect(0, top + 3, W, 96, 255);
    font_.draw_text(canvas, 14, top + 68, "‹", 42, cand_offset_ > 0 ? 0 : 180);
    font_.draw_text(canvas, W - 36, top + 68, "›", 42,
                    cand_offset_ + 6 < static_cast<int>(candidates_.size()) ? 0 : 180);

    int slot_w = (W - 96) / 6;
    for (int i = 0; i < 6; ++i) {
        size_t idx = static_cast<size_t>(cand_offset_ + i);
        if (idx >= candidates_.size()) break;
        int cx = 48 + i * slot_w;
        if (i > 0) canvas.draw_vline(cx, top + 20, 62, 190);
        std::string num = std::to_string(i + 1) + ".";
        int nw = font_.measure_width(num, 26);
        int cw = font_.measure_width(candidates_[idx], 38);
        int total_w = nw + 2 + cw;
        int sx = cx + std::max(6, (slot_w - total_w) / 2);
        font_.draw_text(canvas, sx, top + 66, num, 26, 70);
        font_.draw_text_clipped(canvas, sx + nw + 2, top + 68, std::max(40, cx + slot_w - (sx + nw + 2) - 4),
                                candidates_[idx], 38, 0);
    }
    canvas.draw_hline(0, top + 100, W, 120);

    auto draw_key = [&](int x, int y, int w, int h, const std::string& lbl, int font_px,
                        bool inverted = false, bool fn = false) {
        uint8_t bg = inverted ? 0 : (fn ? 228 : 255);
        uint8_t fg = inverted ? 255 : 0;
        canvas.fill_rect(x, y, w, h, bg);
        canvas.stroke_rect(x, y, w, h, 2, 0);
        int tw = font_.measure_width(lbl, font_px);
        font_.draw_text(canvas, x + (w - tw) / 2, y + h / 2 + font_px * 35 / 100, lbl, font_px, fg);
    };

    bool show_upper = (!chinese_mode_ && shift_on_);
    auto key_label = [&](const char* lower) -> std::string {
        if (show_upper && lower[0] >= 'a' && lower[0] <= 'z') {
            return std::string(1, static_cast<char>(lower[0] - 'a' + 'A'));
        }
        return std::string(lower);
    };

    // Row 0: 10 large 44px letter keys
    int kw0 = (W - 32 - 9 * 8) / 10;
    for (int i = 0; i < 10; ++i) {
        draw_key(16 + i * (kw0 + 8), top + 114, kw0, 114, key_label(kRow0[i]), 44);
    }
    // Row 1: 9 large 44px letter keys
    int kw1 = (W - 112 - 8 * 8) / 9;
    for (int i = 0; i < 9; ++i) {
        draw_key(56 + i * (kw1 + 8), top + 242, kw1, 114, key_label(kRow1[i]), 44);
    }
    // Row 2: [大写] + 7 letters (44px) + [退格]
    int side_w = (W - 32 - 8 * 8) * 14 / 100;
    int kw2 = (W - 32 - 2 * side_w - 8 * 8) / 7;
    draw_key(16, top + 370, side_w, 114, "大写", 34, show_upper, true);
    int r2_x = 16 + side_w + 8;
    for (int i = 0; i < 7; ++i) {
        draw_key(r2_x + i * (kw2 + 8), top + 370, kw2, 114, key_label(kRow2[i]), 44);
    }
    int bk_x = r2_x + 7 * (kw2 + 8);
    draw_key(bk_x, top + 370, W - 16 - bk_x, 114, "退格", 34, false, true);

    // Bottom row: proportional to W -> [中/英] [清空] [空格] [收起] [搜索]
    int by = top + 498;
    int b0 = W * 16 / 100;
    int b1 = W * 14 / 100;
    int b2 = W * 30 / 100;
    int b3 = W * 15 / 100;
    int x0 = 16;
    int x1 = x0 + b0 + 10;
    int x2 = x1 + b1 + 10;
    int x3 = x2 + b2 + 10;
    int x4 = x3 + b3 + 10;
    int b4 = W - 16 - x4;
    draw_key(x0, by, b0, 114, chinese_mode_ ? "中/英" : "英/中", 36, false, true);
    draw_key(x1, by, b1, 114, "清空", 36, false, true);
    draw_key(x2, by, b2, 114, "空格", 36, false, false);
    draw_key(x3, by, b3, 114, "收起", 36, false, true);
    draw_key(x4, by, b4, 114, "搜索", 36, true,  false);
}

} // namespace wr
