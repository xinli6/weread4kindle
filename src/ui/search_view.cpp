#include "ui/search_view.hpp"
#include "render/image.hpp"
#include <algorithm>
#include <array>
#include <cctype>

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

void SearchView::enter(const std::vector<BookItem>& shelf_books) {
    shelf_books_ = shelf_books;
    shelf_results_.clear();
    query_text_.clear();
    raw_pinyin_.clear();
    seg_pinyin_.clear();
    candidates_.clear();
    cand_offset_ = 0;
    results_.clear();
    active_tab_ = 1;
    detail_visible_ = false;
    detail_status_.clear();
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

void SearchView::filter_shelf_results() {
    shelf_results_.clear();
    if (query_text_.empty()) return;
    auto to_low = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    std::string qlow = to_low(query_text_);
    for (const auto& b : shelf_books_) {
        if (to_low(b.title).find(qlow) != std::string::npos ||
            to_low(b.author).find(qlow) != std::string::npos) {
            SearchBookResult sr;
            sr.book = b;
            sr.on_shelf = true;
            shelf_results_.push_back(std::move(sr));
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

void SearchView::run_search(bool hide_kb) {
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
    status_msg_.clear();
    result_page_ = 0;
    if (query_text_.empty()) {
        shelf_results_.clear();
        results_.clear();
        dirty_ = true;
        return;
    }

    filter_shelf_results();
    std::string err;
    if (!api_.search_books(query_text_, results_, &err)) {
        status_msg_ = err;
    } else {
        // Cross-check on_shelf against user's local bookshelf
        for (auto& sr : results_) {
            if (!sr.on_shelf) {
                for (const auto& sb : shelf_books_) {
                    if (sb.book_id == sr.book.book_id) { sr.on_shelf = true; break; }
                }
            }
        }
        if (results_.empty() && shelf_results_.empty()) {
            status_msg_ = "未找到相关书籍";
        } else if (hide_kb) {
            kb_visible_ = false;
        }
    }
    // If shelf has matches and all-results failed/empty, switch to shelf tab automatically
    if (results_.empty() && !shelf_results_.empty()) active_tab_ = 0;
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
            // Instant search immediately after selecting a Chinese word!
            run_search(false);
        }
        return;
    }

    // 2. QWERTY rows (kKbTop + 108 .. kKbTop + 494, 3 rows x 128px)
    if (y >= kKbTop + 108 && y < kKbTop + 494) {
        auto push_letter = [&](char c) {
            if (chinese_mode_) {
                raw_pinyin_.push_back(c);
                update_pinyin();
                dirty_ = true; fast_kb_refresh_ = true;
            } else {
                if (shift_on_ && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                query_text_.push_back(c);
                if (query_text_.size() >= 2) run_search(false);
                else { dirty_ = true; fast_kb_refresh_ = true; }
            }
        };
        int row = (y - (kKbTop + 108)) / 128;
        if (row == 0) {
            int col = std::clamp((x - 16) * 10 / (W - 32), 0, 9);
            push_letter(kRow0[col][0]);
        } else if (row == 1) {
            int col = std::clamp((x - 56) * 9 / (W - 112), 0, 8);
            push_letter(kRow1[col][0]);
        } else if (row == 2) {
            // Row 2: [大写] + 7 letters (z..m) + [退格]
            int side_w = (W - 32 - 8 * 8) * 14 / 100;
            int left_end = 16 + side_w + 4;
            int right_start = W - 16 - side_w - 4;
            if (x < left_end) {
                if (chinese_mode_) {
                    if (!raw_pinyin_.empty()) { query_text_ += raw_pinyin_; raw_pinyin_.clear(); }
                    chinese_mode_ = false;
                    shift_on_ = true;
                    update_pinyin();
                } else {
                    shift_on_ = !shift_on_;
                }
                dirty_ = true; fast_kb_refresh_ = true;
            } else if (x >= right_start) {
                if (!raw_pinyin_.empty()) {
                    raw_pinyin_.pop_back();
                    update_pinyin();
                    dirty_ = true; fast_kb_refresh_ = true;
                } else {
                    pop_last_utf8_char(query_text_);
                    if (!query_text_.empty()) run_search(false);
                    else { shelf_results_.clear(); results_.clear(); status_msg_.clear(); dirty_ = true; }
                }
            } else {
                int mid_w = std::max(1, right_start - left_end);
                int col = std::clamp((x - left_end) * 7 / mid_w, 0, 6);
                push_letter(kRow2[col][0]);
            }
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
            shelf_results_.clear();
            results_.clear();
            status_msg_.clear();
            update_pinyin();
            dirty_ = true; fast_kb_refresh_ = true;
        } else if (x < W * 63 / 100) {
            if (chinese_mode_ && !candidates_.empty()) {
                query_text_ += candidates_[0];
                raw_pinyin_.clear();
                update_pinyin();
                run_search(false);
            } else {
                query_text_.push_back(' ');
                dirty_ = true; fast_kb_refresh_ = true;
            }
        } else if (x < W * 79 / 100) {
            kb_visible_ = false;
            dirty_ = true; fast_kb_refresh_ = false;
        } else {
            run_search(true);
        }
    }
}

SearchAction SearchView::handle_event(const InputEvent& ev, BookItem& selected_book) {
    if (ev.type == EventType::Quit) return SearchAction::Quit;

    const int W = view_w_;
    const int H = view_h_;

    // ---- Book Detail Sub-Page ----
    if (detail_visible_) {
        if (ev.type == EventType::MenuToggle) {
            detail_visible_ = false;
            dirty_ = true;
            return SearchAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Top bar: [‹ 返回搜索]
            if (ev.y < 116 && ev.x < 280) {
                detail_visible_ = false;
                dirty_ = true;
                return SearchAction::None;
            }
            // Action buttons row (y: 500..608)
            if (ev.y >= 496 && ev.y <= 616) {
                if (ev.x < W / 2) {
                    // [加入书架]
                    if (!detail_book_.on_shelf) {
                        std::string err;
                        if (api_.add_to_shelf(detail_book_.book.book_id, &err)) {
                            detail_book_.on_shelf = true;
                            shelf_modified_ = true;
                            shelf_books_.push_back(detail_book_.book);
                            filter_shelf_results();
                            for (auto& sr : results_) {
                                if (sr.book.book_id == detail_book_.book.book_id) sr.on_shelf = true;
                            }
                            detail_status_ = "已成功加入书架";
                        } else {
                            detail_status_ = err.empty() ? "加入书架失败" : err;
                        }
                        dirty_ = true;
                    }
                    return SearchAction::None;
                } else {
                    // [开始阅读]
                    selected_book = detail_book_.book;
                    detail_visible_ = false;
                    return SearchAction::OpenBook;
                }
            }
        }
        return SearchAction::None;
    }

    const int kb_top = H - 628;
    bool has_query = !query_text_.empty();
    const auto& cur_list = (active_tab_ == 0) ? shelf_results_ : results_;
    int list_top = has_query ? 190 : 126;
    int per_page = kb_visible_ ? std::max(2, (kb_top - list_top) / 170) : std::max(4, (H - list_top - 114) / 170);
    int max_pages = std::max(1, static_cast<int>((cur_list.size() + per_page - 1) / per_page));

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
            if (ev.x > W - 192) { run_search(true); return SearchAction::None; }
            if (!kb_visible_) { kb_visible_ = true; dirty_ = true; fast_kb_refresh_ = false; }
            return SearchAction::None;
        }

        // 2-tab bar when query is active (y: 116..186): [书架] | [全部结果]
        if (has_query && ev.y >= 116 && ev.y < 188) {
            int new_tab = (ev.x < W / 2) ? 0 : 1;
            if (new_tab != active_tab_) {
                active_tab_ = new_tab;
                result_page_ = 0;
                dirty_ = true;
                fast_kb_refresh_ = false;
            }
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

        // Empty query state -> hot search chips (y: 200..430, 2 rows x 108px)
        if (!has_query && ev.y >= 200 && ev.y < 430) {
            int row = (ev.y - 200) / 108;
            int col = std::clamp((ev.x - 48) * 3 / (W - 96), 0, 2);
            size_t idx = static_cast<size_t>(row * 3 + col);
            if (idx < hot_keywords_.size()) {
                query_text_ = hot_keywords_[idx];
                raw_pinyin_.clear();
                update_pinyin();
                run_search(true);
            }
            return SearchAction::None;
        }

        // Search result rows -> open Book Detail page (no direct reading or row [+书架] button!)
        if (has_query && !cur_list.empty() && ev.y >= list_top) {
            int row = (ev.y - list_top) / 170;
            if (row >= 0 && row < per_page) {
                size_t idx = static_cast<size_t>(result_page_ * per_page + row);
                if (idx < cur_list.size()) {
                    detail_book_ = cur_list[idx];
                    // If opened from shelf tab, enrich intro/category/publisher from all-results if matched
                    if (detail_book_.intro.empty()) {
                        for (const auto& r : results_) {
                            if (r.book.book_id == detail_book_.book.book_id) {
                                detail_book_.intro = r.intro;
                                detail_book_.category = r.category;
                                detail_book_.publisher = r.publisher;
                                detail_book_.rating_pct = r.rating_pct;
                                break;
                            }
                        }
                    }
                    detail_status_.clear();
                    detail_visible_ = true;
                    dirty_ = true;
                    fast_kb_refresh_ = false;
                    return SearchAction::None;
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

    if (detail_visible_) {
        render_book_detail(canvas);
        display.present(canvas.data(), RefreshMode::FullFlash);
        return;
    }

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
        font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "输入书名或作者（即时搜索）", 30, 95);
    } else {
        font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
    }

    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int sw = font_.measure_width("搜索", 34);
    font_.draw_text(canvas, btn_x + (btn_w - sw) / 2, 72, "搜索", 34, 255);
    canvas.fill_rect(0, 114, W, 3, 0);

    bool has_query = !query_text_.empty();
    const auto& cur_list = (active_tab_ == 0) ? shelf_results_ : results_;
    int list_top = has_query ? 190 : 126;
    int per_page = kb_visible_ ? std::max(2, (kb_top - list_top) / 170) : std::max(4, (H - list_top - 114) / 170);

    if (!has_query) {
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
    } else {
        // 2-tab bar: [ 书架 (N) ] | [ 全部结果 (M) ]
        std::string t0 = "书架 (" + std::to_string(shelf_results_.size()) + ")";
        std::string t1 = "全部结果 (" + std::to_string(results_.size()) + ")";
        int half_w = W / 2;
        int w0 = font_.measure_width(t0, 32);
        int w1 = font_.measure_width(t1, 32);
        font_.draw_text(canvas, (half_w - w0) / 2, 164, t0, 32, active_tab_ == 0 ? 0 : 100, active_tab_ == 0);
        font_.draw_text(canvas, half_w + (half_w - w1) / 2, 164, t1, 32, active_tab_ == 1 ? 0 : 100, active_tab_ == 1);
        canvas.draw_hline(0, 184, W, 180);
        if (active_tab_ == 0) canvas.fill_rect(half_w / 4, 180, half_w / 2, 5, 0);
        else canvas.fill_rect(half_w + half_w / 4, 180, half_w / 2, 5, 0);

        if (cur_list.empty()) {
            std::string empty_tip = (active_tab_ == 0)
                ? "书架中未找到「" + query_text_ + "」"
                : (!status_msg_.empty() ? status_msg_ : "未找到相关书籍");
            font_.draw_text_clipped(canvas, 48, 252, W - 96, empty_tip, 32, 60);
        } else {
            size_t start = static_cast<size_t>(result_page_ * per_page);
            size_t end = std::min(cur_list.size(), start + per_page);
            for (size_t i = start; i < end; ++i) {
                int row = static_cast<int>(i - start);
                int top = list_top + row * 170;
                const auto& sr = cur_list[i];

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

                // Clean full-width text (no right-side [+ 书架] button!)
                int tx = cov_x + cov_w + 24;
                int text_max_w = std::max(160, W - tx - 44);
                font_.draw_text_clipped(canvas, tx, top + 52, text_max_w, sr.book.title, 38, 0, true);
                std::string meta = sr.book.author;
                if (sr.on_shelf && active_tab_ == 1) meta += "  ·  已在书架";
                font_.draw_text_clipped(canvas, tx, top + 96, text_max_w, meta, 28, 35);
                if (!sr.intro.empty()) {
                    font_.draw_text_clipped(canvas, tx, top + 138, text_max_w, sr.intro, 26, 65);
                }
                canvas.draw_hline(48, top + 166, W - 96, 200);
            }
        }
    }

    if (kb_visible_) {
        render_keyboard(canvas);
    } else {
        canvas.draw_hline(0, H - 110, W, 140);
        int max_pages = std::max(1, static_cast<int>((cur_list.size() + per_page - 1) / per_page));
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

void SearchView::render_book_detail(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    // Top bar
    font_.draw_text(canvas, 40, 74, "‹ 返回搜索", 36, 0);
    std::string hdr = "书籍详情";
    int hw = font_.measure_width(hdr, 36);
    font_.draw_text(canvas, (W - hw) / 2, 74, hdr, 36, 0, true);
    canvas.fill_rect(0, 114, W, 3, 0);

    // Cover (left) + Book metadata (right)
    const int cov_x = 56;
    const int cov_y = 148;
    const int cov_w = 228;
    const int cov_h = 320;
    bool drew_cov = false;
    if (!detail_book_.book.cover_url.empty()) {
        std::string cov_path;
        if (api_.fetch_cover(detail_book_.book.book_id, detail_book_.book.cover_url, cov_path, true)) {
            GrayImage gi;
            if (load_eink_image(cov_path, cov_w, cov_h, gi, ImageFitMode::Cover)) {
                canvas.blit_gray(cov_x, cov_y, gi.width, gi.height, gi.pixels.data());
                drew_cov = true;
            }
        }
    }
    if (!drew_cov) {
        canvas.fill_rect(cov_x, cov_y, cov_w, cov_h, 236);
        font_.draw_text_clipped(canvas, cov_x + 20, cov_y + 170, cov_w - 40, detail_book_.book.title, 30, 50);
    }
    canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 2, 40);

    int tx = cov_x + cov_w + 36;
    int tw_max = W - tx - 48;
    // Wrap title up to 2 lines
    int ty = cov_y + 44;
    if (font_.measure_width(detail_book_.book.title, 40) <= tw_max) {
        font_.draw_text(canvas, tx, ty, detail_book_.book.title, 40, 0, true);
        ty += 56;
    } else {
        size_t pos = 0, split = 0;
        int cur_w = 0;
        while (pos < detail_book_.book.title.size()) {
            size_t prev = pos;
            uint32_t cp = utf8_next(detail_book_.book.title, pos);
            if (cp == 0) break;
            int adv = font_.get_glyph(cp, 38, true).advance_x;
            if (cur_w + adv > tw_max && prev > 0) { split = prev; break; }
            cur_w += adv;
            split = pos;
        }
        if (split > 0 && split < detail_book_.book.title.size()) {
            font_.draw_text_clipped(canvas, tx, ty, tw_max, detail_book_.book.title.substr(0, split), 38, 0, true);
            ty += 50;
            font_.draw_text_clipped(canvas, tx, ty, tw_max, detail_book_.book.title.substr(split), 38, 0, true);
            ty += 54;
        } else {
            font_.draw_text_clipped(canvas, tx, ty, tw_max, detail_book_.book.title, 38, 0, true);
            ty += 54;
        }
    }

    if (!detail_book_.book.author.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "作者：" + detail_book_.book.author, 30, 35);
        ty += 46;
    }
    if (!detail_book_.category.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "分类：" + detail_book_.category, 28, 60);
        ty += 42;
    }
    if (!detail_book_.publisher.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "出版：" + detail_book_.publisher, 28, 60);
        ty += 42;
    }
    if (detail_book_.rating_pct > 0) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max,
                                "微信读书推荐值：" + std::to_string(detail_book_.rating_pct) + "%", 28, 30);
    }

    // Two large side-by-side action buttons: [ 加入书架 / 已在书架 ]  [ 开始阅读 ]
    int btn_y = 508;
    int btn_h = 92;
    int gap = 28;
    int bw = (W - 112 - gap) / 2;
    int bx1 = 56;
    int bx2 = bx1 + bw + gap;

    if (detail_book_.on_shelf) {
        canvas.fill_rect(bx1, btn_y, bw, btn_h, 236);
        canvas.stroke_rect(bx1, btn_y, bw, btn_h, 2, 120);
        int lw = font_.measure_width("已在书架", 34);
        font_.draw_text(canvas, bx1 + (bw - lw) / 2, btn_y + 58, "已在书架", 34, 80);
    } else {
        canvas.stroke_rect(bx1, btn_y, bw, btn_h, 3, 0);
        int lw = font_.measure_width("+ 加入书架", 34);
        font_.draw_text(canvas, bx1 + (bw - lw) / 2, btn_y + 58, "+ 加入书架", 34, 0, true);
    }

    canvas.fill_rect(bx2, btn_y, bw, btn_h, 0);
    int rw = font_.measure_width("开始阅读", 34);
    font_.draw_text(canvas, bx2 + (bw - rw) / 2, btn_y + 58, "开始阅读", 34, 255, true);

    int sec_y = 640;
    if (!detail_status_.empty()) {
        int stw = font_.measure_width(detail_status_, 28);
        font_.draw_text(canvas, (W - stw) / 2, sec_y, detail_status_, 28, 20);
        sec_y += 42;
    }

    canvas.draw_hline(56, sec_y, W - 112, 180);
    sec_y += 48;
    font_.draw_text(canvas, 56, sec_y, "内容简介", 34, 0, true);
    sec_y += 48;

    std::string intro = detail_book_.intro.empty() ? "暂无本书简介，点击「开始阅读」即可直接打开阅读。" : detail_book_.intro;
    int max_w = W - 112;
    size_t pos = 0;
    while (pos < intro.size() && sec_y < H - 64) {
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
        if (!line.empty()) {
            font_.draw_text(canvas, 56, sec_y, line, 32, 30);
            sec_y += 48;
        }
    }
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
