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

} // namespace

SearchView::SearchView(WeReadApi& api, FontEngine& font, PinyinEngine& pinyin)
    : api_(api), font_(font), kb_(pinyin, font) {
    kb_.configure("搜索", "收起", false);
}

void SearchView::enter(const std::vector<BookItem>& shelf_books) {
    shelf_books_ = shelf_books;
    shelf_results_.clear();
    query_text_.clear();
    kb_.reset(true);
    results_.clear();
    active_tab_ = 1;
    detail_visible_ = false;
    detail_status_.clear();
    result_page_ = 0;
    status_msg_.clear();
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

void SearchView::run_search(bool hide_kb) {
    kb_.flush_composing(query_text_);
    status_msg_.clear();
    result_page_ = 0;
    if (query_text_.empty()) {
        shelf_results_.clear();
        results_.clear();
        dirty_ = true;
        fast_kb_refresh_ = false;
        return;
    }

    filter_shelf_results();
    std::string err;
    if (!api_.search_books(query_text_, results_, &err)) {
        status_msg_ = err;
    } else {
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
    if (results_.empty() && !shelf_results_.empty()) active_tab_ = 0;
    dirty_ = true;
    fast_kb_refresh_ = false;
}

void SearchView::handle_keyboard_tap(int x, int y) {
    KbEvent ke = kb_.handle_tap(x, y, view_w_, view_h_, query_text_);
    if (ke == KbEvent::ComposingChanged) {
        dirty_ = true;
        fast_kb_refresh_ = true;
    } else if (ke == KbEvent::ModeChanged) {
        dirty_ = true;
        fast_kb_refresh_ = false;
    } else if (ke == KbEvent::TextChanged) {
        if (query_text_.empty()) {
            shelf_results_.clear();
            results_.clear();
            status_msg_.clear();
            dirty_ = true;
            fast_kb_refresh_ = false;
        } else if (!kb_.has_composing() && (kb_.is_chinese_mode() || query_text_.size() >= 2)) {
            run_search(false);
        } else {
            dirty_ = true;
            fast_kb_refresh_ = true;
        }
    } else if (ke == KbEvent::Dismiss) {
        kb_visible_ = false;
        dirty_ = true;
        fast_kb_refresh_ = false;
    } else if (ke == KbEvent::Submit) {
        run_search(true);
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

    const int kb_top = H - PinyinKeyboard::kHeight;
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
                kb_.clear_composing();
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

void SearchView::render_input_bar(Canvas& canvas) const {
    const int W = canvas.width();
    canvas.fill_rect(0, 0, W, 114, 255);
    font_.draw_text(canvas, 40, 74, "‹ 书架", 36, 0);
    int btn_w = 146;
    int btn_x = W - 40 - btn_w;
    int box_w = btn_x - 200 - 18;
    canvas.stroke_rect(200, 22, box_w, 72, 2, 0);
    std::string display_q = query_text_;
    const std::string& py = kb_.segmented_pinyin().empty() ? kb_.raw_pinyin() : kb_.segmented_pinyin();
    if (!py.empty()) display_q += (display_q.empty() ? "" : " ") + py;
    if (display_q.empty()) {
        font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "输入书名或作者（即时搜索）", 30, 95);
    } else {
        font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
    }
    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int sw = font_.measure_width("搜索", 34);
    font_.draw_text(canvas, btn_x + (btn_w - sw) / 2, 72, "搜索", 34, 255);
    canvas.fill_rect(0, 114, W, 3, 0);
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

    const int kb_top = H - PinyinKeyboard::kHeight;

    // Ultra-fast DU partial refresh when only composing pinyin or paging candidates (< 80ms!)
    if (fast_kb_refresh_ && !force_full && kb_visible_) {
        fast_kb_refresh_ = false;
        render_input_bar(canvas);
        Rect top_r{196, 18, W - 390, 80};
        display.present(canvas.data(), RefreshMode::FastPartial, &top_r);
        kb_.render_top_strip(canvas);
        Rect strip_r{0, kb_top, W, PinyinKeyboard::kTopStripHeight};
        display.present(canvas.data(), RefreshMode::FastPartial, &strip_r);
        return;
    }

    canvas.clear(255);
    render_input_bar(canvas);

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
        kb_.render(canvas);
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

} // namespace wr
