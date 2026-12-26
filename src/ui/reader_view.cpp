#include "ui/reader_view.hpp"
#include "core/log.hpp"
#include "render/image.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace wr {

ReaderView::ReaderView(WeReadApi& api, SyncService& sync, FontEngine& font, PinyinEngine& pinyin,
                       AppConfig& cfg, Display& display, Input& input)
    : api_(api), sync_(sync), font_(font), pinyin_(pinyin), cfg_(cfg), display_(display), input_(input) {}

ReaderView::~ReaderView() {
    stop_background_download();
}

bool ReaderView::open_book(const BookItem& book) {
    stop_background_download();
    book_ = book;
    chapters_.clear();
    pages_.clear();
    cur_blocks_.clear();
    cur_chapter_pos_ = 0;
    cur_page_ = 0;
    panel_ = PanelMode::None;
    toc_top_only_ = false;
    toc_collapsed_groups_.clear();
    toc_show_notes_ = false;
    notes_.clear();
    notes_loaded_ = false;
    notes_page_ = 0;
    notes_status_.clear();
    bs_query_.clear();
    bs_raw_pinyin_.clear();
    bs_seg_pinyin_.clear();
    bs_candidates_.clear();
    bs_hits_.clear();
    bs_status_.clear();
    bs_page_ = 0;
    bs_kb_visible_ = true;
    has_jump_back_ = false;
    jump_back_chapter_ = 0;
    jump_back_page_ = 0;
    pending_font_download_idx_ = -1;
    turns_since_full_ = 0;
    last_rendered_dl_done_ = -1;
    footer_dirty_ = false;
    error_msg_.clear();
    toast_msg_.clear();

    std::string err;
    if (!api_.fetch_chapters(book_.book_id, chapters_, &err)) {
        error_msg_ = "目录加载失败: " + err;
        dirty_ = true;
        return false;
    }

    // Some WeRead TXT books omit "第N章" in both chapterInfos and body text while the
    // official app displays chapter numbers. Auto-prepend "第N章 " cleanly when absent.
    if (book_.format == "txt" && !chapters_.empty()) {
        auto starts_with_any = [](const std::string& s, std::initializer_list<const char*> prefixes) {
            for (const char* p : prefixes) {
                size_t n = std::char_traits<char>::length(p);
                if (s.size() >= n && s.compare(0, n, p) == 0) return true;
            }
            return false;
        };
        auto is_front_or_back_matter = [&](const std::string& t) {
            return starts_with_any(t, {
                "序", "自序", "代序", "前言", "引子", "楔子", "导言", "导读",
                "内容简介", "作者简介", "简介", "目录", "版权", "封",
                "后记", "尾声", "番外", "附录", "致谢", "结语", "跋", "完本感言"
            });
        };
        auto already_numbered = [&](const std::string& t) {
            if (t.empty()) return true;
            if (std::isdigit(static_cast<unsigned char>(t[0]))) return true;
            return starts_with_any(t, {"第", "卷", "Chapter", "CHAPTER", "chapter", "Prologue", "Epilogue"});
        };

        int main_count = 0, unnumbered_count = 0;
        for (const auto& ch : chapters_) {
            if (ch.title.empty() || is_front_or_back_matter(ch.title)) continue;
            ++main_count;
            if (!already_numbered(ch.title)) ++unnumbered_count;
        }
        if (main_count > 0 && unnumbered_count * 2 > main_count) {
            int seq = 0;
            for (auto& ch : chapters_) {
                if (ch.title.empty() || is_front_or_back_matter(ch.title)) continue;
                ++seq;
                if (!already_numbered(ch.title)) {
                    ch.title = "第" + std::to_string(seq) + "章 " + ch.title;
                }
            }
        }
    }

    BookProgress prog;
    int target_uid = book_.chapter_uid;
    int target_offset = book_.chapter_offset;
    if (book_.book_id.rfind("MP_", 0) != 0 && api_.fetch_book_progress(book_.book_id, prog)) {
        if (prog.chapter_uid > 0) {
            target_uid = prog.chapter_uid;
            target_offset = prog.chapter_offset;
            book_.progress_pct = prog.progress_pct;
        }
    }

    int start_idx = 0;
    if (target_uid > 0) {
        for (size_t i = 0; i < chapters_.size(); ++i) {
            if (chapters_[i].chapter_uid == target_uid) {
                start_idx = static_cast<int>(i);
                break;
            }
        }
    }

    if (!load_chapter(start_idx, false, target_offset)) {
        return false;
    }

    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
    std::string snippet = pages_.empty() || pages_[cur_page_].lines.empty() ? "" : pages_[cur_page_].lines[0].text;
    sync_.start_reading(book_.book_id, ch.chapter_uid, ch.chapter_idx, target_offset, book_.progress_pct, snippet);

    cfg_.last_book_id = book_.book_id;
    cfg_.save();
    return true;
}

void ReaderView::close_book() {
    stop_background_download();
    sync_.sync_now(static_cast<int64_t>(std::time(nullptr)));
}

bool ReaderView::load_chapter(int chapter_list_idx, bool jump_to_end, int target_offset, bool force_refresh) {
    if (chapter_list_idx < 0 || chapter_list_idx >= static_cast<int>(chapters_.size())) return false;
    cur_chapter_pos_ = chapter_list_idx;
    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];

    std::string html, err;
    if (!api_.fetch_chapter_content(book_.book_id, ch.chapter_uid, book_.format, html, &err,
                                    force_refresh, ch.review_id)) {
        error_msg_ = "章节加载失败: " + err;
        pages_.clear();
        dirty_ = true;
        return false;
    }
    error_msg_.clear();
    cur_blocks_ = Paginator::html_to_blocks(html, book_.book_id);
    // Only probe already-cached images here; uncached images lazy-load on the current page in render_page()
    // so image-heavy chapters & WeChat MP articles open and clear cache instantly without freezing!
    for (auto& blk : cur_blocks_) {
        if (blk.kind == ContentBlock::Kind::Image && !blk.image_url.empty() &&
            (blk.orig_w <= 0 || blk.orig_h <= 0)) {
            std::string img_path = api_.cached_image_path(book_.book_id, blk.image_url);
            if (!img_path.empty()) {
                probe_image_size(img_path, blk.orig_w, blk.orig_h);
            }
        }
    }
    repaginate_current();

    if (jump_to_end && !pages_.empty()) {
        cur_page_ = static_cast<int>(pages_.size()) - 1;
    } else if (target_offset > 0 && !pages_.empty()) {
        cur_page_ = 0;
        for (size_t i = 0; i < pages_.size(); ++i) {
            if (static_cast<int>(pages_[i].end_char_offset) >= target_offset) {
                cur_page_ = static_cast<int>(i);
                break;
            }
        }
    } else {
        cur_page_ = 0;
    }

    dirty_ = true;
    prefetch_next_chapter();
    return true;
}

void ReaderView::repaginate_current() {
    PageMetrics m;
    m.page_width = display_.width();
    m.page_height = display_.height();
    m.margin_x = cfg_.margin_x;
    m.margin_top = cfg_.margin_top + 24;
    m.margin_bottom = cfg_.margin_bottom + 24;
    m.font_size = cfg_.font_size;
    m.line_spacing = cfg_.line_spacing;
    const std::string& title = (cur_chapter_pos_ < static_cast<int>(chapters_.size()))
        ? chapters_[static_cast<size_t>(cur_chapter_pos_)].title : "";
    pages_ = Paginator::paginate_blocks(title, cur_blocks_, font_, m);
    if (cur_page_ >= static_cast<int>(pages_.size())) {
        cur_page_ = std::max(0, static_cast<int>(pages_.size()) - 1);
    }
}

void ReaderView::prefetch_next_chapter() {
    if (cur_chapter_pos_ + 1 < static_cast<int>(chapters_.size())) {
        const auto& next_ch = chapters_[static_cast<size_t>(cur_chapter_pos_ + 1)];
        std::string dummy;
        api_.fetch_chapter_content(book_.book_id, next_ch.chapter_uid, book_.format, dummy);
    }
}

void ReaderView::update_sync_position() {
    if (chapters_.empty() || pages_.empty()) return;
    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
    const auto& pg = pages_[static_cast<size_t>(cur_page_)];
    int pct = chapters_.empty() ? 0 : (cur_chapter_pos_ * 100) / static_cast<int>(chapters_.size());
    std::string snippet = pg.lines.empty() ? "" : pg.lines[0].text;
    sync_.update_position(ch.chapter_uid, ch.chapter_idx, static_cast<int>(pg.start_char_offset), pct, snippet);
}

std::string ReaderView::current_font_display_name() const {
    const std::string& cur = font_.loaded_font_path();
    if (cur.empty()) return "系统默认";
    for (const auto& f : fonts_) {
        if (!f.local_path.empty() && f.local_path == cur) return f.name;
    }
    size_t slash = cur.rfind('/');
    std::string base = (slash == std::string::npos) ? cur : cur.substr(slash + 1);
    size_t dot = base.rfind('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    return base.empty() ? "系统默认" : base;
}

void ReaderView::start_background_download(bool force_refresh) {
    if (dl_active_.load()) {
        // Tapping again while downloading cancels cleanly
        dl_cancel_.store(true);
        toast_msg_ = "正在取消下载...";
        panel_ = PanelMode::None;
        dirty_ = true;
        return;
    }
    if (dl_thread_.joinable()) dl_thread_.join();
    if (chapters_.empty()) return;

    dl_cancel_.store(false);
    dl_done_.store(0);
    dl_total_.store(static_cast<int>(chapters_.size()));
    dl_active_.store(true);
    last_rendered_dl_done_ = 0;

    // Close menu immediately so user keeps reading while downloading in background!
    panel_ = PanelMode::None;
    dirty_ = true;

    BookItem book_copy = book_;
    std::vector<ChapterInfo> chs_copy = chapters_;
    dl_thread_ = std::thread([this, book_copy, chs_copy, force_refresh]() {
        api_.download_full_book(book_copy, chs_copy, [this](int done, int total, const std::string&) {
            dl_done_.store(done);
            dl_total_.store(total);
            return !dl_cancel_.load();
        }, force_refresh);
        dl_active_.store(false);
    });
}

void ReaderView::stop_background_download() {
    dl_cancel_.store(true);
    if (dl_thread_.joinable()) {
        dl_thread_.join();
    }
    dl_active_.store(false);
}

void ReaderView::run_font_download(Canvas& canvas, int font_idx) {
    if (font_idx < 0 || font_idx >= static_cast<int>(fonts_.size())) return;
    FontItem& fi = fonts_[static_cast<size_t>(font_idx)];

    // Render inline progress inside the bottom half-screen font panel so top text remains visible
    const int W = canvas.width();
    const int top = 800;
    const int box_h = 260;
    const int bx = 60, by = top + 180, bw = W - 120;
    Rect modal_rect{bx, by, bw, box_h};

    int last_pct = -10;
    auto draw_dl = [&](int pct, const std::string& sub) {
        canvas.fill_rect(bx, by, bw, box_h, 255);
        canvas.stroke_rect(bx, by, bw, box_h, 2, 0);
        font_.draw_text_clipped(canvas, bx + 40, by + 64, bw - 80, "下载字体 · " + fi.name, 30, 0);
        font_.draw_text_clipped(canvas, bx + 40, by + 116, bw - 80, sub, 24, 50);

        int bar_x = bx + 40, bar_y = by + 148, bar_w = bw - 80, bar_h = 14;
        canvas.fill_rect(bar_x, bar_y, bar_w, bar_h, 230);
        int fill_w = bar_w * std::clamp(pct, 0, 100) / 100;
        if (fill_w > 0) canvas.fill_rect(bar_x, bar_y, fill_w, bar_h, 0);

        std::string hint = "轻触任意处取消";
        int hw = font_.measure_width(hint, 22);
        font_.draw_text(canvas, bx + (bw - hw) / 2, by + box_h - 28, hint, 22, 110);
        display_.present(canvas.data(), RefreshMode::FastPartial, &modal_rect);
    };

    draw_dl(0, "连接中...");
    std::string err;
    bool ok = api_.download_official_font(fi, [&](int64_t now_b, int64_t total_b) {
        int64_t denom = (total_b > 0) ? total_b : std::max<int64_t>(1, fi.zip_size);
        int pct = static_cast<int>(std::min<int64_t>(100, (now_b * 100) / denom));
        if (pct - last_pct >= 5 || pct == 100) {
            last_pct = pct;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.1f / %.1f MB (%d%%)",
                          now_b / 1048576.0, denom / 1048576.0, pct);
            draw_dl(pct, pct >= 100 ? "解压并应用中..." : std::string(buf));
        }
        InputEvent ev = input_.poll(0);
        if (ev.type == EventType::Tap || ev.type == EventType::Quit) return false;
        return true;
    }, &err);

    if (ok && !fi.local_path.empty()) {
        cfg_.font_path = fi.local_path;
        cfg_.save();
        font_.reload(cfg_.font_path);
        repaginate_current();
        toast_msg_ = "已应用: " + fi.name;
        // Stay in half-screen FontPicker so user immediately sees live preview in the top half!
    } else {
        toast_msg_ = "下载失败: " + err;
    }
    dirty_ = true;
}

void ReaderView::tick(int64_t now_sec) {
    sync_.tick(now_sec);
    if (dl_active_.load()) {
        int cur = dl_done_.load();
        if (cur != last_rendered_dl_done_) {
            last_rendered_dl_done_ = cur;
            footer_dirty_ = true;
        }
    } else if (last_rendered_dl_done_ >= 0) {
        last_rendered_dl_done_ = -1;
        if (dl_thread_.joinable()) dl_thread_.join();
        toast_msg_ = dl_cancel_.load() ? "已取消下载" : "全本离线完成";
        footer_dirty_ = true;
    }
}

ReaderAction ReaderView::handle_event(const InputEvent& ev) {
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    if (ev.type == EventType::Quit) {
        close_book();
        return ReaderAction::Quit;
    }
    if (ev.type == EventType::Sleep) {
        sync_.on_sleep(now);
        return ReaderAction::None;
    }

    sync_.on_user_activity(now);
    if (ev.type != EventType::None) toast_msg_.clear();

    // ---- 0. Full-Screen Image Viewer (prev/next, rotate, fit-width scroll, contrast boost) ----
    if (panel_ == PanelMode::ImageViewer) {
        const int H = display_.height();
        const int W = display_.width();
        const int nav_y = H - 184;
        const int bar_y = H - 112;
        const int view_h = nav_y - 16;

        auto step_image = [&](int delta) -> bool {
            int next_idx = viewer_img_idx_ + delta;
            if (next_idx >= 0 && next_idx < static_cast<int>(viewer_img_urls_.size())) {
                viewer_img_idx_ = next_idx;
                viewer_img_url_ = viewer_img_urls_[static_cast<size_t>(viewer_img_idx_)];
                viewer_rotation_ = 0;
                viewer_scroll_y_ = 0;
                viewer_img_total_h_ = 0;
                dirty_ = true;
                return true;
            }
            return false;
        };

        auto scroll_or_step = [&](int delta) {
            int max_scroll = std::max(0, viewer_img_total_h_ - view_h);
            int step = std::max(120, view_h * 80 / 100);
            if (viewer_fit_width_ && max_scroll > 0) {
                if (delta > 0 && viewer_scroll_y_ < max_scroll) {
                    viewer_scroll_y_ = std::min(max_scroll, viewer_scroll_y_ + step);
                    dirty_ = true;
                    return;
                }
                if (delta < 0 && viewer_scroll_y_ > 0) {
                    viewer_scroll_y_ = std::max(0, viewer_scroll_y_ - step);
                    dirty_ = true;
                    return;
                }
            }
            step_image(delta);
        };

        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            scroll_or_step(-1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            scroll_or_step(1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y >= bar_y) {
                int col = std::clamp(ev.x * 5 / W, 0, 4);
                if (col == 0) {
                    viewer_rotation_ = (viewer_rotation_ + 270) % 360;
                    viewer_scroll_y_ = 0;
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 1) {
                    viewer_rotation_ = (viewer_rotation_ + 90) % 360;
                    viewer_scroll_y_ = 0;
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 2) {
                    viewer_fit_width_ = !viewer_fit_width_;
                    viewer_scroll_y_ = 0;
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 3) {
                    viewer_high_contrast_ = !viewer_high_contrast_;
                    dirty_ = true;
                    return ReaderAction::None;
                }
                // col == 4: [关闭]
                panel_ = PanelMode::None;
                turns_since_full_ = cfg_.full_refresh_every;
                dirty_ = true;
                return ReaderAction::None;
            }
            if (ev.y >= nav_y) {
                if (ev.x < W / 3) step_image(-1);
                else if (ev.x > (W * 2) / 3) step_image(1);
                return ReaderAction::None;
            }
            // In FitWidth tall-image mode, tapping top/bottom 25% scrolls up/down
            if (viewer_fit_width_ && viewer_img_total_h_ > view_h) {
                if (ev.y < view_h * 28 / 100) { scroll_or_step(-1); return ReaderAction::None; }
                if (ev.y > view_h * 72 / 100) { scroll_or_step(1); return ReaderAction::None; }
            }
            // Tapping left/right edge flips prev/next; tapping center closes viewer
            if (ev.x < W * 22 / 100 && step_image(-1)) return ReaderAction::None;
            if (ev.x > W * 78 / 100 && step_image(1)) return ReaderAction::None;
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        return ReaderAction::None;
    }

    // ---- 1. TOC & My Book Notes Overlay (official E-Ink tabs: 目录 | 笔记) ----
    if (panel_ == PanelMode::Toc) {
        const int W = display_.width();
        const int H = display_.height();
        int toc_per_page = std::max(8, (H - 232) / 120);
        int notes_per_page = std::max(4, (H - 232) / 200);
        auto visible = build_visible_toc();
        int max_toc_pages = std::max(1, static_cast<int>((visible.size() + toc_per_page - 1) / toc_per_page));
        int max_notes_pages = std::max(1, static_cast<int>((notes_.size() + notes_per_page - 1) / notes_per_page));
        if (toc_page_ >= max_toc_pages) toc_page_ = max_toc_pages - 1;
        if (notes_page_ >= max_notes_pages) notes_page_ = max_notes_pages - 1;

        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (toc_show_notes_) {
                if (notes_page_ + 1 < max_notes_pages) { ++notes_page_; dirty_ = true; }
            } else {
                if (toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (toc_show_notes_) {
                if (notes_page_ > 0) { --notes_page_; dirty_ = true; }
            } else {
                if (toc_page_ > 0) { --toc_page_; dirty_ = true; }
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Top bar (y < 114): [目录] [笔记]  ...  [只看一级/刷新] [当前章] [关闭]
            if (ev.y < 114) {
                int x_close = W - 36 - 96;
                int x_cur   = x_close - 14 - 124;
                int x_mode  = x_cur - 14 - 156;
                if (ev.x < 168) {
                    if (toc_show_notes_) { toc_show_notes_ = false; dirty_ = true; }
                } else if (ev.x >= 168 && ev.x < 330) {
                    toc_show_notes_ = true;
                    if (!notes_loaded_) load_book_notes(false);
                    dirty_ = true;
                } else if (ev.x >= x_close - 10) {
                    panel_ = PanelMode::None;
                    dirty_ = true;
                } else if (toc_show_notes_) {
                    if (ev.x >= x_cur - 8 && ev.x < x_close - 10) {
                        load_book_notes(true);
                        dirty_ = true;
                    }
                } else {
                    if (ev.x >= x_cur - 8 && ev.x < x_close - 10) {
                        jump_toc_to_current();
                        dirty_ = true;
                    } else if (toc_has_hierarchy() && ev.x >= x_mode - 8 && ev.x < x_cur - 8) {
                        toc_top_only_ = !toc_top_only_;
                        toc_collapsed_groups_.clear();
                        toc_page_ = 0;
                        dirty_ = true;
                    }
                }
                return ReaderAction::None;
            }
            if (ev.y > H - 114) {
                if (toc_show_notes_) {
                    if (ev.x < W / 3 && notes_page_ > 0) { --notes_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && notes_page_ + 1 < max_notes_pages) { ++notes_page_; dirty_ = true; }
                } else {
                    if (ev.x < W / 3 && toc_page_ > 0) { --toc_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
                }
                return ReaderAction::None;
            }
            if (toc_show_notes_) {
                int row = (ev.y - 122) / 200;
                if (row >= 0 && row < notes_per_page) {
                    size_t idx = static_cast<size_t>(notes_page_ * notes_per_page + row);
                    if (idx < notes_.size()) {
                        jump_to_note(notes_[idx]);
                    }
                }
                return ReaderAction::None;
            }
            int row = (ev.y - 122) / 120;
            if (row >= 0 && row < toc_per_page) {
                size_t vidx = static_cast<size_t>(toc_page_ * toc_per_page + row);
                if (vidx < visible.size()) {
                    int ch_idx = visible[vidx];
                    // Tap left fold triangle on a parent chapter -> toggle collapse/expand
                    if (ev.x < 126 && toc_group_has_children(ch_idx)) {
                        if (toc_top_only_) {
                            // Expanding a single group exits global top-only mode and collapses others
                            toc_top_only_ = false;
                            int min_lv = toc_min_level();
                            toc_collapsed_groups_.clear();
                            for (int i = 0; i < static_cast<int>(chapters_.size()); ++i) {
                                if (chapters_[static_cast<size_t>(i)].level <= min_lv &&
                                    toc_group_has_children(i) && i != ch_idx) {
                                    toc_collapsed_groups_.insert(i);
                                }
                            }
                        } else if (toc_collapsed_groups_.count(ch_idx)) {
                            toc_collapsed_groups_.erase(ch_idx);
                        } else {
                            toc_collapsed_groups_.insert(ch_idx);
                        }
                        dirty_ = true;
                        return ReaderAction::None;
                    }
                    if (ch_idx != cur_chapter_pos_) {
                        jump_back_chapter_ = cur_chapter_pos_;
                        jump_back_page_ = cur_page_;
                        has_jump_back_ = true;
                    }
                    panel_ = PanelMode::None;
                    load_chapter(ch_idx, false);
                    update_sync_position();
                    sync_.sync_now(now);
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 2. Half-screen Font Picker (anchored at H - 668, top half previews live text!) ----
    if (panel_ == PanelMode::FontPicker) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 668;
        constexpr int kFontsPerPage = 5;
        int max_pages = std::max(1, static_cast<int>((fonts_.size() + kFontsPerPage - 1) / kFontsPerPage));
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (font_page_ + 1 < max_pages) { ++font_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (font_page_ > 0) { --font_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < top) {
                panel_ = PanelMode::None;
                dirty_ = true;
                return ReaderAction::None;
            }
            if (ev.y < top + 86) {
                if (ev.x < 300) { panel_ = PanelMode::Typography; dirty_ = true; }
                else if (ev.x > W - 240) { panel_ = PanelMode::None; dirty_ = true; }
                return ReaderAction::None;
            }
            if (ev.y > H - 82) {
                if (ev.x < W / 3 && font_page_ > 0) { --font_page_; dirty_ = true; }
                else if (ev.x > (W * 2) / 3 && font_page_ + 1 < max_pages) { ++font_page_; dirty_ = true; }
                return ReaderAction::None;
            }
            int row = (ev.y - (top + 86)) / 100;
            if (row >= 0 && row < kFontsPerPage) {
                int idx = font_page_ * kFontsPerPage + row;
                if (idx < static_cast<int>(fonts_.size())) {
                    const auto& fi = fonts_[static_cast<size_t>(idx)];
                    if (!fi.local_path.empty()) {
                        cfg_.font_path = fi.local_path;
                        cfg_.save();
                        font_.reload(cfg_.font_path);
                        repaginate_current();
                        dirty_ = true;
                    } else {
                        pending_font_download_idx_ = idx;
                        dirty_ = true;
                    }
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 3. Half-screen "Aa" Typography Panel (anchored at H - 508) ----
    if (panel_ == PanelMode::Typography) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 508;
        if (ev.type == EventType::MenuToggle) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
        if (ev.type == EventType::Tap) {
            if (ev.y < top) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
            int pill_w = (W - 256 - 140) / 2;
            if (ev.y >= top + 25 && ev.y < top + 140) {
                if (ev.x >= 200 && ev.x < 200 + pill_w + 40 && cfg_.font_size > 22) {
                    cfg_.font_size -= 2; cfg_.save(); repaginate_current(); dirty_ = true;
                } else if (ev.x >= 200 + pill_w + 100 && cfg_.font_size < 64) {
                    cfg_.font_size += 2; cfg_.save(); repaginate_current(); dirty_ = true;
                }
            } else if (ev.y >= top + 140 && ev.y < top + 255 && ev.x >= 200) {
                int seg = (ev.x - 200) * 3 / (W - 260);
                if (seg == 0) cfg_.line_spacing = 1.35f;
                else if (seg == 1) cfg_.line_spacing = 1.55f;
                else cfg_.line_spacing = 1.85f;
                cfg_.save(); repaginate_current(); dirty_ = true;
            } else if (ev.y >= top + 255 && ev.y < top + 370 && ev.x >= 200) {
                int seg = (ev.x - 200) * 3 / (W - 260);
                if (seg == 0) cfg_.margin_x = 40;
                else if (seg == 1) cfg_.margin_x = 58;
                else cfg_.margin_x = 88;
                cfg_.save(); repaginate_current(); dirty_ = true;
            } else if (ev.y >= top + 370) {
                if (fonts_.empty()) fonts_ = api_.list_fonts();
                font_page_ = 0;
                panel_ = PanelMode::FontPicker;
                dirty_ = true;
            }
        }
        return ReaderAction::None;
    }

    // ---- 4. Half-screen Brightness Panel (anchored at H - 268) ----
    if (panel_ == PanelMode::Brightness) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 268;
        if (ev.type == EventType::MenuToggle) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
        if (ev.type == EventType::Tap) {
            if (ev.y < top) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
            int fl = display_.get_frontlight();
            if (fl >= 0) {
                if (ev.x < 220) display_.set_frontlight(fl - 2);
                else if (ev.x > W - 220) display_.set_frontlight(fl + 2);
                else {
                    int lvl = (ev.x - 220) * 24 / (W - 440);
                    display_.set_frontlight(std::clamp(lvl, 0, 24));
                }
                dirty_ = true;
            }
        }
        return ReaderAction::None;
    }

    // ---- 5. Main Menu (Top bar y:0..110 + Bottom bar anchored at H - 248) ----
    if (panel_ == PanelMode::MainMenu) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 248;
        if (ev.type == EventType::MenuToggle) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
        if (ev.type == EventType::Tap) {
            if (ev.y < 110) {
                if (ev.x < 180) { close_book(); return ReaderAction::BackToShelf; }
                int x_sync  = W - 28 - 96;
                int x_dl    = x_sync - 12 - 136;
                int x_clear = x_dl - 12 - 112;
                if (ev.x >= x_clear - 6 && ev.x < x_dl - 6) {
                    // [清缓存]: clear ONLY current book's cache and reload current chapter
                    stop_background_download();
                    panel_ = PanelMode::None;
                    api_.clear_book_cache(book_.book_id);
                    if (load_chapter(cur_chapter_pos_, false, 0, true)) {
                        toast_msg_ = "本书缓存已清空";
                    }
                    turns_since_full_ = cfg_.full_refresh_every;
                    dirty_ = true;
                } else if (ev.x >= x_dl - 6 && ev.x < x_sync - 6) {
                    int cached_cnt = api_.count_cached_chapters(book_.book_id, chapters_);
                    bool already_offline = (cached_cnt >= static_cast<int>(chapters_.size()) && !chapters_.empty());
                    if (!already_offline) {
                        start_background_download(false);
                    }
                } else if (ev.x >= x_sync - 6) {
                    update_sync_position();
                    sync_.sync_now(now);
                    dirty_ = true;
                }
                return ReaderAction::None;
            }
            if (ev.y < top) {
                panel_ = PanelMode::None;
                dirty_ = true;
                return ReaderAction::None;
            }
            if (ev.y < top + 115) {
                if (ev.x < 240 && cur_chapter_pos_ > 0) {
                    load_chapter(cur_chapter_pos_ - 1, false);
                    update_sync_position();
                } else if (ev.x > W - 240 && cur_chapter_pos_ + 1 < static_cast<int>(chapters_.size())) {
                    load_chapter(cur_chapter_pos_ + 1, false);
                    update_sync_position();
                    sync_.sync_now(now);
                }
                return ReaderAction::None;
            }
            int col = std::clamp(ev.x * 5 / W, 0, 4);
            if (col == 0) { panel_ = PanelMode::Toc; jump_toc_to_current(); dirty_ = true; }
            else if (col == 1) { open_book_search(); }
            else if (col == 2) { panel_ = PanelMode::Brightness; dirty_ = true; }
            else if (col == 3) { panel_ = PanelMode::Typography; dirty_ = true; }
            else if (col == 4) { panel_ = PanelMode::None; turns_since_full_ = cfg_.full_refresh_every; dirty_ = true; }
        }
        return ReaderAction::None;
    }

    // ---- 5b. In-Book Full-Text Instant Search Overlay ----
    if (panel_ == PanelMode::BookSearch) {
        const int W = display_.width();
        const int H = display_.height();
        const int kb_top = H - 628;
        int per_page = bs_kb_visible_ ? std::max(2, (kb_top - 126) / 148) : std::max(4, (H - 236) / 148);
        int max_pages = std::max(1, static_cast<int>((bs_hits_.size() + per_page - 1) / per_page));

        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (bs_page_ + 1 < max_pages) { ++bs_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (bs_page_ > 0) { --bs_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Top bar (y < 116)
            if (ev.y < 116) {
                if (ev.x < 196) {
                    panel_ = PanelMode::None;
                    turns_since_full_ = cfg_.full_refresh_every;
                    dirty_ = true;
                    return ReaderAction::None;
                }
                if (ev.x > W - 192) {
                    run_book_search(true);
                    return ReaderAction::None;
                }
                if (!bs_kb_visible_) { bs_kb_visible_ = true; dirty_ = true; }
                return ReaderAction::None;
            }
            // Keyboard area
            if (bs_kb_visible_ && ev.y >= kb_top) {
                handle_bs_keyboard_tap(ev.x, ev.y);
                return ReaderAction::None;
            }
            // Bottom pager when keyboard hidden
            if (!bs_kb_visible_ && ev.y > H - 118) {
                if (ev.x < W / 3 && bs_page_ > 0) { --bs_page_; dirty_ = true; }
                else if (ev.x > (W * 2) / 3 && bs_page_ + 1 < max_pages) { ++bs_page_; dirty_ = true; }
                else if (ev.x >= W / 3 && ev.x <= (W * 2) / 3) { bs_kb_visible_ = true; dirty_ = true; }
                return ReaderAction::None;
            }
            // Tap a search hit -> jump directly to chapter & matching page!
            if (!bs_hits_.empty() && ev.y >= 122) {
                int row = (ev.y - 122) / 148;
                if (row >= 0 && row < per_page) {
                    size_t idx = static_cast<size_t>(bs_page_ * per_page + row);
                    if (idx < bs_hits_.size()) {
                        jump_to_search_hit(bs_hits_[idx]);
                        return ReaderAction::None;
                    }
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 6. Normal Reading Mode ----
    bool go_next = (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft);
    bool go_prev = (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight);

    if (ev.type == EventType::MenuToggle) {
        panel_ = PanelMode::MainMenu;
        dirty_ = true;
        return ReaderAction::None;
    }

    if (ev.type == EventType::Tap) {
        const int W = display_.width();
        const int H = display_.height();
        // 1-tap [‹ 返回原处] pill on footer bar after jumping via search or TOC
        if (has_jump_back_ && ev.y >= H - 82 && ev.x >= W / 2 - 140 && ev.x <= W / 2 + 140) {
            int dst_ch = jump_back_chapter_;
            int dst_pg = jump_back_page_;
            has_jump_back_ = false;
            if (dst_ch != cur_chapter_pos_ || pages_.empty()) {
                load_chapter(dst_ch, false, 0);
            }
            cur_page_ = std::clamp(dst_pg, 0, std::max(0, static_cast<int>(pages_.size()) - 1));
            turns_since_full_ = cfg_.full_refresh_every;
            update_sync_position();
            toast_msg_ = "已返回原阅读位置";
            dirty_ = true;
            return ReaderAction::None;
        }
        // Check if user tapped on an illustration to open full-screen ImageViewer
        if (!pages_.empty() && cur_page_ >= 0 && cur_page_ < static_cast<int>(pages_.size())) {
            const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
            for (const auto& img : pg.images) {
                if (ev.x >= img.x - 16 && ev.x <= img.x + img.max_w + 16 &&
                    ev.y >= img.y - 16 && ev.y <= img.y + img.max_h + 16) {
                    viewer_img_urls_.clear();
                    viewer_img_idx_ = -1;
                    for (const auto& blk : cur_blocks_) {
                        if (blk.kind == ContentBlock::Kind::Image && !blk.image_url.empty()) {
                            if (viewer_img_idx_ < 0 && blk.image_url == img.url) {
                                viewer_img_idx_ = static_cast<int>(viewer_img_urls_.size());
                            }
                            viewer_img_urls_.push_back(blk.image_url);
                        }
                    }
                    if (viewer_img_urls_.empty() || viewer_img_idx_ < 0) {
                        viewer_img_urls_.push_back(img.url);
                        viewer_img_idx_ = static_cast<int>(viewer_img_urls_.size()) - 1;
                    }
                    viewer_img_url_ = img.url;
                    viewer_rotation_ = 0;
                    viewer_high_contrast_ = false;
                    viewer_fit_width_ = false;
                    viewer_scroll_y_ = 0;
                    viewer_img_total_h_ = 0;
                    panel_ = PanelMode::ImageViewer;
                    dirty_ = true;
                    return ReaderAction::None;
                }
            }
        }
        int third = display_.width() / 3;
        if (ev.x < third) go_prev = true;
        else if (ev.x > third * 2) go_next = true;
        else {
            panel_ = PanelMode::MainMenu;
            dirty_ = true;
            return ReaderAction::None;
        }
    }

    if (go_next) {
        if (cur_page_ + 1 < static_cast<int>(pages_.size())) {
            ++cur_page_;
            ++turns_since_full_;
            update_sync_position();
            dirty_ = true;
        } else if (cur_chapter_pos_ + 1 < static_cast<int>(chapters_.size())) {
            load_chapter(cur_chapter_pos_ + 1, false);
            ++turns_since_full_;
            update_sync_position();
            sync_.sync_now(now);
        }
    } else if (go_prev) {
        if (cur_page_ > 0) {
            --cur_page_;
            ++turns_since_full_;
            update_sync_position();
            dirty_ = true;
        } else if (cur_chapter_pos_ > 0) {
            load_chapter(cur_chapter_pos_ - 1, true);
            ++turns_since_full_;
            update_sync_position();
        }
    }
    return ReaderAction::None;
}

void ReaderView::render(Canvas& canvas, bool force_full_refresh) {
    if (pending_font_download_idx_ >= 0) {
        int idx = pending_font_download_idx_;
        pending_font_download_idx_ = -1;
        run_font_download(canvas, idx);
        force_full_refresh = true;
    }

    // Fast footer-only partial update when background download advances (zero distraction!)
    if (!dirty_ && !force_full_refresh && footer_dirty_ && panel_ == PanelMode::None) {
        footer_dirty_ = false;
        const int W = canvas.width();
        const int H = canvas.height();
        Rect footer_rect{0, H - 56, W, 56};
        canvas.fill_rect(footer_rect.x, footer_rect.y, footer_rect.w, footer_rect.h, 255);

        std::string status_part;
        if (dl_active_.load()) {
            status_part = "后台下载 " + std::to_string(dl_done_.load()) + "/" + std::to_string(dl_total_.load());
        } else {
            status_part = !toast_msg_.empty() ? toast_msg_ : sync_.last_sync_status();
        }
        std::string left_info = std::to_string(cur_page_ + 1) + "/" + std::to_string(std::max<size_t>(1, pages_.size())) +
                                "  " + status_part +
                                "  " + std::to_string(sync_.total_session_seconds() / 60) + "分钟";
        font_.draw_text(canvas, cfg_.margin_x, H - 28, left_info, 22, 110);

        std::time_t now = std::time(nullptr);
        std::tm tmb{};
        localtime_r(&now, &tmb);
        char tbuf[16];
        std::strftime(tbuf, sizeof(tbuf), "%H:%M", &tmb);
        std::string right_info = std::string(tbuf);
        int bat = display_.get_battery_percent();
        if (bat >= 0) right_info += "  " + std::to_string(bat) + "%";
        int rw = font_.measure_width(right_info, 22);
        font_.draw_text(canvas, W - cfg_.margin_x - rw, H - 28, right_info, 22, 110);

        display_.present(canvas.data(), RefreshMode::QualityPartial, &footer_rect);
        return;
    }

    if (!dirty_ && !force_full_refresh) return;
    dirty_ = false;
    footer_dirty_ = false;

    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    if (panel_ == PanelMode::ImageViewer) {
        render_image_viewer(canvas);
        display_.present(canvas.data(), RefreshMode::FullFlash);
        return;
    }

    if (panel_ == PanelMode::Toc) {
        render_toc_overlay(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::BookSearch) {
        render_book_search(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    // Crisp high-contrast header
    std::string ch_title = (cur_chapter_pos_ < static_cast<int>(chapters_.size()))
        ? chapters_[static_cast<size_t>(cur_chapter_pos_)].title : "";
    font_.draw_text_clipped(canvas, cfg_.margin_x, 50, W - cfg_.margin_x * 2 - 260, ch_title, 24, 55);
    font_.draw_text_clipped(canvas, W - cfg_.margin_x - 240, 50, 240, book_.title, 24, 65);

    bool has_images = false;
    if (!error_msg_.empty()) {
        font_.draw_text_clipped(canvas, cfg_.margin_x, 220, W - cfg_.margin_x * 2, error_msg_, 30, 30);
    } else if (!pages_.empty()) {
        const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
        for (const auto& img : pg.images) {
            std::string img_path;
            GrayImage gi;
            if (api_.fetch_image(book_.book_id, img.url, img_path) &&
                load_eink_image(img_path, img.max_w, img.max_h, gi)) {
                int draw_x = img.x + (img.max_w - gi.width) / 2;
                int draw_y = img.y + (img.max_h - gi.height) / 2;
                canvas.blit_gray(draw_x, draw_y, gi.width, gi.height, gi.pixels.data());
                has_images = true;
            } else {
                canvas.stroke_rect(img.x + 80, img.y + 10, img.max_w - 160, std::min(img.max_h - 20, 120), 1, 160);
                std::string ph = "[插图未加载]";
                int pw = font_.measure_width(ph, 22);
                font_.draw_text(canvas, img.x + (img.max_w - pw) / 2, img.y + 72, ph, 22, 130);
            }
        }
        for (const auto& line : pg.lines) {
            font_.draw_text(canvas, line.x_offset, line.y_baseline, line.text, line.font_size, 0, line.is_heading);
        }
    }

    // Subtle footer (shows background download progress cleanly without any popup)
    std::string status_part;
    if (dl_active_.load()) {
        status_part = "后台下载 " + std::to_string(dl_done_.load()) + "/" + std::to_string(dl_total_.load());
    } else {
        status_part = !toast_msg_.empty() ? toast_msg_ : sync_.last_sync_status();
    }
    std::string left_info = std::to_string(cur_page_ + 1) + "/" + std::to_string(std::max<size_t>(1, pages_.size())) +
                            "  " + status_part +
                            "  " + std::to_string(sync_.total_session_seconds() / 60) + "分钟";
    font_.draw_text(canvas, cfg_.margin_x, H - 26, left_info, 24, 50);

    std::time_t now = std::time(nullptr);
    std::tm tmb{};
    localtime_r(&now, &tmb);
    char tbuf[16];
    std::strftime(tbuf, sizeof(tbuf), "%H:%M", &tmb);
    std::string right_info = std::string(tbuf);
    int bat = display_.get_battery_percent();
    if (bat >= 0) right_info += "  " + std::to_string(bat) + "%";
    int rw = font_.measure_width(right_info, 24);
    font_.draw_text(canvas, W - cfg_.margin_x - rw, H - 26, right_info, 24, 50);

    // Unobtrusive 1-tap [‹ 返回原处] pill in footer center after jumping via search or TOC
    if (has_jump_back_ && panel_ == PanelMode::None) {
        std::string jb = "‹ 返回原处";
        int jw = font_.measure_width(jb, 24);
        int pw = jw + 32;
        int px = (W - pw) / 2;
        int py = H - 56;
        canvas.fill_rect(px, py, pw, 42, 242);
        canvas.stroke_rect(px, py, pw, 42, 2, 0);
        font_.draw_text(canvas, px + 16, py + 30, jb, 24, 0);
    }

    // Draw active official-style overlay (top half text stays visible for live preview!)
    if (panel_ == PanelMode::MainMenu) {
        render_top_bar(canvas);
        render_main_menu(canvas);
    } else if (panel_ == PanelMode::Typography) {
        render_typography_panel(canvas);
    } else if (panel_ == PanelMode::FontPicker) {
        render_font_panel(canvas);
    } else if (panel_ == PanelMode::Brightness) {
        render_brightness_panel(canvas);
    }

    bool do_full = force_full_refresh || (has_images && panel_ == PanelMode::None) ||
                   (turns_since_full_ >= cfg_.full_refresh_every);
    if (do_full) turns_since_full_ = 0;

    display_.present(canvas.data(), do_full ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
}

void ReaderView::render_top_bar(Canvas& canvas) {
    const int W = canvas.width();
    canvas.fill_rect(0, 0, W, 110, 255);
    canvas.fill_rect(0, 108, W, 2, 0);

    font_.draw_text(canvas, 36, 70, "‹ 书架", 32, 0);

    int x_sync  = W - 28 - 96;
    int x_dl    = x_sync - 12 - 136;
    int x_clear = x_dl - 12 - 112;

    int title_max_w = std::max(180, x_clear - 196);
    font_.draw_text_clipped(canvas, 174, 70, title_max_w, book_.title, 30, 0);

    auto draw_btn = [&](int x, int w, const std::string& lbl) {
        canvas.stroke_rect(x, 28, w, 54, 2, 60);
        int lw = font_.measure_width(lbl, 24);
        font_.draw_text(canvas, x + (w - lw) / 2, 64, lbl, 24, 0);
    };

    draw_btn(x_clear, 112, "清缓存");

    int cached_cnt = api_.count_cached_chapters(book_.book_id, chapters_);
    std::string dl_txt;
    if (dl_active_.load()) {
        dl_txt = "下载 " + std::to_string(dl_done_.load()) + "/" + std::to_string(dl_total_.load());
    } else if (cached_cnt >= static_cast<int>(chapters_.size()) && !chapters_.empty()) {
        dl_txt = "已离线";
    } else {
        dl_txt = "下载整本";
    }
    draw_btn(x_dl,   136, dl_txt);
    draw_btn(x_sync,  96, "同步");
}

void ReaderView::render_main_menu(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 248;

    canvas.fill_rect(0, top, W, H - top, 255);
    canvas.fill_rect(0, top, W, 2, 0);

    // Chapter stepper + progress bar
    font_.draw_text(canvas, 44, top + 66, "‹ 上一章", 26, cur_chapter_pos_ > 0 ? 0 : 170);
    int nw = font_.measure_width("下一章 ›", 26);
    font_.draw_text(canvas, W - 44 - nw, top + 66, "下一章 ›", 26,
                    cur_chapter_pos_ + 1 < static_cast<int>(chapters_.size()) ? 0 : 170);

    int pct = chapters_.empty() ? 0 : ((cur_chapter_pos_ + 1) * 100 / static_cast<int>(chapters_.size()));
    std::string pinfo = std::to_string(cur_chapter_pos_ + 1) + "/" + std::to_string(chapters_.size()) +
                        " 章  ·  " + std::to_string(pct) + "%";
    int pw = font_.measure_width(pinfo, 22);
    font_.draw_text(canvas, (W - pw) / 2, top + 48, pinfo, 22, 60);

    int bx = 240, by = top + 70, bw = W - 480, bh = 8;
    canvas.fill_rect(bx, by, bw, bh, 224);
    int fw = bw * std::clamp(pct, 0, 100) / 100;
    if (fw > 0) canvas.fill_rect(bx, by, fw, bh, 0);

    canvas.draw_hline(40, top + 114, W - 80, 210);

    // 5 clean official E-Ink bottom tabs (pure black, bold size)
    const char* tabs[5] = {"目录", "搜本书", "亮度", "Aa 排版", "刷新"};
    int col_w = W / 5;
    for (int i = 0; i < 5; ++i) {
        int tw = font_.measure_width(tabs[i], 30);
        font_.draw_text(canvas, i * col_w + (col_w - tw) / 2, top + 190, tabs[i], 30, 0);
    }
}

void ReaderView::render_typography_panel(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 508;

    canvas.fill_rect(0, top, W, H - top, 255);
    canvas.fill_rect(0, top, W, 2, 0);

    auto draw_pill = [&](int x, int y, int w, int h, const std::string& label, bool active) {
        if (active) {
            canvas.fill_rect(x, y, w, h, 0);
            int tw = font_.measure_width(label, 26);
            font_.draw_text(canvas, x + (w - tw) / 2, y + h / 2 + 10, label, 26, 255);
        } else {
            canvas.stroke_rect(x, y, w, h, 2, 120);
            int tw = font_.measure_width(label, 26);
            font_.draw_text(canvas, x + (w - tw) / 2, y + h / 2 + 10, label, 26, 0);
        }
    };

    // Row 1: Font size
    font_.draw_text(canvas, 56, top + 84, "字号", 30, 0);
    int pill_w = (W - 256 - 140) / 2;
    draw_pill(200, top + 40, pill_w, 68, "A-", false);
    std::string sz_str = std::to_string(cfg_.font_size);
    int szw = font_.measure_width(sz_str, 30);
    font_.draw_text(canvas, 200 + pill_w + (140 - szw) / 2, top + 84, sz_str, 30, 0);
    draw_pill(200 + pill_w + 140, top + 40, pill_w, 68, "A+", false);

    // Row 2: Line spacing
    font_.draw_text(canvas, 56, top + 196, "行距", 30, 0);
    int seg_w = (W - 256 - 40) / 3;
    draw_pill(200, top + 152, seg_w, 68, "紧凑", cfg_.line_spacing < 1.45f);
    draw_pill(200 + seg_w + 20, top + 152, seg_w, 68, "适中", cfg_.line_spacing >= 1.45f && cfg_.line_spacing < 1.70f);
    draw_pill(200 + (seg_w + 20) * 2, top + 152, seg_w, 68, "宽松", cfg_.line_spacing >= 1.70f);

    // Row 3: Margins
    font_.draw_text(canvas, 56, top + 308, "边距", 30, 0);
    draw_pill(200, top + 264, seg_w, 68, "窄", cfg_.margin_x <= 48);
    draw_pill(200 + seg_w + 20, top + 264, seg_w, 68, "适中", cfg_.margin_x > 48 && cfg_.margin_x <= 72);
    draw_pill(200 + (seg_w + 20) * 2, top + 264, seg_w, 68, "宽", cfg_.margin_x > 72);

    canvas.draw_hline(56, top + 364, W - 112, 160);

    // Row 4: Font selector entry (official WeRead style)
    font_.draw_text(canvas, 56, top + 434, "字体", 30, 0);
    std::string fname = current_font_display_name() + "  ›";
    int fw = font_.measure_width(fname, 30);
    font_.draw_text(canvas, W - 56 - fw, top + 434, fname, 30, 0);
}

void ReaderView::render_font_panel(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 668;
    constexpr int kFontsPerPage = 5;

    canvas.fill_rect(0, top, W, H - top, 255);
    canvas.fill_rect(0, top, W, 2, 0);

    // Header
    font_.draw_text(canvas, 48, top + 56, "‹ 返回排版", 26, 40);
    int tw = font_.measure_width("选择字体", 30);
    font_.draw_text(canvas, (W - tw) / 2, top + 56, "选择字体", 30, 0);
    int cw = font_.measure_width("完成", 26);
    font_.draw_text(canvas, W - 48 - cw, top + 56, "完成", 26, 0);
    canvas.draw_hline(40, top + 84, W - 80, 200);

    size_t start = static_cast<size_t>(font_page_ * kFontsPerPage);
    size_t end = std::min(fonts_.size(), start + kFontsPerPage);
    for (size_t i = start; i < end; ++i) {
        int row = static_cast<int>(i - start);
        int ry = top + 86 + row * 100;
        const auto& fi = fonts_[i];
        bool is_active = (!fi.local_path.empty() && fi.local_path == font_.loaded_font_path());

        font_.draw_text_clipped(canvas, 56, ry + 62, W - 310, fi.name, 30, 0);

        if (is_active) {
            int bx = W - 196, by = ry + 24, bw = 140, bh = 52;
            canvas.fill_rect(bx, by, bw, bh, 0);
            int lw = font_.measure_width("使用中", 24);
            font_.draw_text(canvas, bx + (bw - lw) / 2, by + 35, "使用中", 24, 255);
        } else if (!fi.local_path.empty()) {
            int lw = font_.measure_width("选用", 26);
            font_.draw_text(canvas, W - 76 - lw, ry + 62, "选用", 26, 60);
        } else {
            char mb[32];
            std::snprintf(mb, sizeof(mb), "下载 %.1fM", fi.zip_size / 1048576.0);
            int bx = W - 226, by = ry + 24, bw = 170, bh = 52;
            canvas.stroke_rect(bx, by, bw, bh, 2, 100);
            int lw = font_.measure_width(mb, 22);
            font_.draw_text(canvas, bx + (bw - lw) / 2, by + 34, mb, 22, 30);
        }
        canvas.draw_hline(56, ry + 98, W - 112, 225);
    }

    // Footer pager
    int max_pages = std::max(1, static_cast<int>((fonts_.size() + kFontsPerPage - 1) / kFontsPerPage));
    std::string pinfo = std::to_string(font_page_ + 1) + " / " + std::to_string(max_pages);
    int pw = font_.measure_width(pinfo, 24);
    font_.draw_text(canvas, (W - pw) / 2, H - 30, pinfo, 24, 80);
    if (font_page_ > 0) font_.draw_text(canvas, 56, H - 30, "‹ 上一页", 24, 0);
    if (font_page_ + 1 < max_pages) {
        int nw = font_.measure_width("下一页 ›", 24);
        font_.draw_text(canvas, W - 56 - nw, H - 30, "下一页 ›", 24, 0);
    }
}

void ReaderView::render_brightness_panel(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 268;

    canvas.fill_rect(0, top, W, H - top, 255);
    canvas.fill_rect(0, top, W, 2, 0);

    int fl = display_.get_frontlight();
    std::string title = "阅读灯亮度  " + (fl >= 0 ? std::to_string(fl) + " / 24" : "不可用");
    int tw = font_.measure_width(title, 28);
    font_.draw_text(canvas, (W - tw) / 2, top + 64, title, 28, 0);

    canvas.stroke_rect(56, top + 114, 120, 72, 2, 60);
    font_.draw_text(canvas, 104, top + 162, "－", 32, 0);

    int sx = 220, sy = top + 144, sw = W - 440, sh = 14;
    canvas.fill_rect(sx, sy, sw, sh, 224);
    if (fl > 0) {
        int fw = sw * std::clamp(fl, 0, 24) / 24;
        canvas.fill_rect(sx, sy, fw, sh, 0);
        canvas.fill_rect(sx + fw - 12, sy - 14, 24, 42, 0);
    }

    canvas.stroke_rect(W - 176, top + 114, 120, 72, 2, 60);
    font_.draw_text(canvas, W - 128, top + 162, "＋", 32, 0);
}

int ReaderView::toc_min_level() const {
    int mn = 99;
    for (const auto& ch : chapters_) {
        if (ch.level > 0 && ch.level < mn) mn = ch.level;
    }
    return mn == 99 ? 1 : mn;
}

bool ReaderView::toc_has_hierarchy() const {
    int mn = toc_min_level();
    for (const auto& ch : chapters_) {
        if (ch.level > mn) return true;
    }
    return false;
}

bool ReaderView::toc_group_has_children(int idx) const {
    if (idx < 0 || idx + 1 >= static_cast<int>(chapters_.size())) return false;
    int mn = toc_min_level();
    if (chapters_[static_cast<size_t>(idx)].level > mn) return false;
    return chapters_[static_cast<size_t>(idx + 1)].level > mn;
}

std::vector<int> ReaderView::build_visible_toc() const {
    std::vector<int> out;
    int mn = toc_min_level();
    bool hiding_children = false;
    for (int i = 0; i < static_cast<int>(chapters_.size()); ++i) {
        int lv = chapters_[static_cast<size_t>(i)].level;
        if (lv <= mn) {
            out.push_back(i);
            hiding_children = toc_top_only_ || (toc_collapsed_groups_.count(i) > 0);
        } else if (!hiding_children) {
            out.push_back(i);
        }
    }
    return out;
}

void ReaderView::jump_toc_to_current() {
    if (chapters_.empty()) { toc_page_ = 0; return; }
    int mn = toc_min_level();
    // If current chapter is a sub-chapter, make sure its parent group is expanded
    if (cur_chapter_pos_ >= 0 && cur_chapter_pos_ < static_cast<int>(chapters_.size()) &&
        chapters_[static_cast<size_t>(cur_chapter_pos_)].level > mn) {
        if (toc_top_only_) {
            toc_top_only_ = false;
            toc_collapsed_groups_.clear();
        }
        for (int i = cur_chapter_pos_ - 1; i >= 0; --i) {
            if (chapters_[static_cast<size_t>(i)].level <= mn) {
                toc_collapsed_groups_.erase(i);
                break;
            }
        }
    }
    auto visible = build_visible_toc();
    int pos_in_vis = 0;
    for (int i = 0; i < static_cast<int>(visible.size()); ++i) {
        if (visible[static_cast<size_t>(i)] == cur_chapter_pos_) { pos_in_vis = i; break; }
    }
    int toc_per_page = std::max(8, (display_.height() - 232) / 120);
    toc_page_ = pos_in_vis / toc_per_page;
}

void ReaderView::render_toc_overlay(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    int toc_per_page = std::max(8, (H - 232) / 120);
    int min_lv = toc_min_level();
    bool has_hier = toc_has_hierarchy();
    auto visible = build_visible_toc();

    // Top-left official tabs: [目录]  [笔记]
    font_.draw_text(canvas, 48, 78, "目录", 40, toc_show_notes_ ? 120 : 0, !toc_show_notes_);
    std::string note_tab = notes_loaded_ ? ("笔记(" + std::to_string(notes_.size()) + ")") : "笔记";
    font_.draw_text(canvas, 172, 78, note_tab, 40, toc_show_notes_ ? 0 : 120, toc_show_notes_);
    if (!toc_show_notes_) canvas.fill_rect(48, 102, 82, 6, 0);
    else canvas.fill_rect(172, 102, std::max(82, font_.measure_width(note_tab, 40)), 6, 0);

    auto draw_hdr_btn = [&](int x, int w, const std::string& lbl, bool active = false) {
        if (active) {
            canvas.fill_rect(x, 28, w, 58, 0);
            int lw = font_.measure_width(lbl, 26);
            font_.draw_text(canvas, x + (w - lw) / 2, 66, lbl, 26, 255);
        } else {
            canvas.stroke_rect(x, 28, w, 58, 2, 40);
            int lw = font_.measure_width(lbl, 26);
            font_.draw_text(canvas, x + (w - lw) / 2, 66, lbl, 26, 0);
        }
    };

    int x_close = W - 36 - 96;
    int x_cur   = x_close - 14 - 124;
    int x_mode  = x_cur - 14 - 156;
    if (toc_show_notes_) {
        draw_hdr_btn(x_cur,   124, "刷新", false);
        draw_hdr_btn(x_close,  96, "关闭", false);
    } else {
        if (has_hier) {
            draw_hdr_btn(x_mode, 156, toc_top_only_ ? "展开全部" : "只看一级", toc_top_only_);
        }
        draw_hdr_btn(x_cur,   124, "当前章", false);
        draw_hdr_btn(x_close,  96, "关闭",   false);
    }
    canvas.fill_rect(0, 112, W, 3, 0);

    if (toc_show_notes_) {
        int notes_per_page = std::max(4, (H - 232) / 200);
        int max_np = std::max(1, static_cast<int>((notes_.size() + notes_per_page - 1) / notes_per_page));
        if (notes_page_ >= max_np) notes_page_ = max_np - 1;

        if (notes_.empty()) {
            std::string tip = !notes_status_.empty() ? notes_status_ : "本书暂无个人划线或笔记";
            font_.draw_text_clipped(canvas, 56, 220, W - 112, tip, 32, 60);
        } else {
            size_t start = static_cast<size_t>(notes_page_ * notes_per_page);
            size_t end = std::min(notes_.size(), start + notes_per_page);
            for (size_t ni = start; ni < end; ++ni) {
                const auto& n = notes_[ni];
                int row = static_cast<int>(ni - start);
                int top = 122 + row * 200;

                // Chapter title + date
                std::string hdr = n.chapter_title;
                if (n.create_time > 0) {
                    std::time_t tt = static_cast<std::time_t>(n.create_time);
                    std::tm tmb{};
                    localtime_r(&tt, &tmb);
                    char dbuf[20];
                    std::strftime(dbuf, sizeof(dbuf), "%Y-%m-%d", &tmb);
                    hdr += "  ·  " + std::string(dbuf);
                }
                font_.draw_text_clipped(canvas, 56, top + 36, W - 112, hdr, 24, 70);

                int y_cur = top + 76;
                if (!n.mark_text.empty()) {
                    // Quote bar + up to 2 lines of highlighted text
                    int quote_h = n.thought.empty() ? 78 : 42;
                    canvas.fill_rect(56, top + 50, 6, quote_h, 120);
                    int max_w = W - 132;
                    size_t pos = 0, split = 0;
                    int cur_w = 0;
                    while (pos < n.mark_text.size()) {
                        size_t prev = pos;
                        uint32_t cp = utf8_next(n.mark_text, pos);
                        if (cp == 0) break;
                        int adv = font_.get_glyph(cp, 28).advance_x;
                        if (cur_w + adv > max_w && prev > 0) { split = prev; break; }
                        cur_w += adv;
                        split = pos;
                    }
                    if (n.thought.empty() && split > 0 && split < n.mark_text.size()) {
                        font_.draw_text_clipped(canvas, 76, y_cur, max_w, n.mark_text.substr(0, split), 28, 30);
                        font_.draw_text_clipped(canvas, 76, y_cur + 40, max_w, n.mark_text.substr(split), 28, 30);
                    } else {
                        font_.draw_text_clipped(canvas, 76, y_cur, max_w, n.mark_text, 28, 40);
                    }
                    y_cur += 48;
                }
                if (!n.thought.empty()) {
                    font_.draw_text_clipped(canvas, 56, y_cur + 10, W - 112, "想法：" + n.thought, 30, 0, true);
                }
                canvas.draw_hline(56, top + 194, W - 112, 200);
            }
        }

        canvas.draw_hline(0, H - 110, W, 140);
        std::string pinfo = std::to_string(notes_page_ + 1) + " / " + std::to_string(max_np);
        int pw = font_.measure_width(pinfo, 32);
        font_.draw_text(canvas, (W - pw) / 2, H - 42, pinfo, 32, 0);
        if (notes_page_ > 0) font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 32, 0);
        if (notes_page_ + 1 < max_np) {
            int nw = font_.measure_width("下一页 ›", 32);
            font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 32, 0);
        }
        return;
    }

    int max_pages = std::max(1, static_cast<int>((visible.size() + toc_per_page - 1) / toc_per_page));
    if (toc_page_ >= max_pages) toc_page_ = max_pages - 1;
    size_t start = static_cast<size_t>(toc_page_ * toc_per_page);
    size_t end = std::min(visible.size(), start + toc_per_page);

    for (size_t vi = start; vi < end; ++vi) {
        int ch_idx = visible[vi];
        const auto& ch = chapters_[static_cast<size_t>(ch_idx)];
        int row = static_cast<int>(vi - start);
        int top = 122 + row * 120;
        bool is_cur = (ch_idx == cur_chapter_pos_);
        if (is_cur) {
            canvas.fill_rect(36, top + 8, W - 72, 102, 232);
            canvas.fill_rect(36, top + 8, 8, 102, 0);
        }

        int depth = std::max(0, ch.level - min_lv);
        bool is_parent = toc_group_has_children(ch_idx);
        bool is_collapsed = is_parent && (toc_top_only_ || toc_collapsed_groups_.count(ch_idx) > 0);

        int text_x = 64 + std::min(depth, 3) * 40;
        if (has_hier) {
            if (is_parent) {
                // Draw crisp solid geometric triangle (CJK fonts lack U+25B8/U+25BE glyphs)
                const int cx = 72;
                const int cy = top + 60;
                if (is_collapsed) {
                    const int half_h = 9;
                    const int left_x = cx - 5;
                    for (int dy = -half_h; dy <= half_h; ++dy) {
                        int w = (half_h - std::abs(dy)) * 12 / half_h + 1;
                        canvas.draw_hline(left_x, cy + dy, w, 0);
                    }
                } else {
                    const int h = 11;
                    const int top_y = cy - 5;
                    for (int dy = 0; dy < h; ++dy) {
                        int half_w = (h - 1 - dy) * 9 / (h - 1);
                        canvas.draw_hline(cx - half_w, top_y + dy, half_w * 2 + 1, 0);
                    }
                }
                text_x = 104;
            } else if (depth == 0) {
                text_x = 104;
            } else {
                text_x = 104 + std::min(depth, 3) * 38;
            }
        }

        bool cached = api_.is_chapter_cached(book_.book_id, ch.chapter_uid, ch.review_id);
        int right_pad = cached ? 168 : 60;
        int font_px = (depth == 0) ? 36 : 32;
        bool bold_row = is_cur || (has_hier && depth == 0);
        font_.draw_text_clipped(canvas, text_x, top + 74, std::max(120, W - text_x - right_pad),
                                ch.title, font_px, 0, bold_row);
        if (cached) {
            int lw = font_.measure_width("已缓存", 26);
            font_.draw_text(canvas, W - 56 - lw, top + 72, "已缓存", 26, 60);
        }
        canvas.draw_hline(56, top + 118, W - 112, 200);
    }

    canvas.draw_hline(0, H - 110, W, 140);
    std::string pinfo = std::to_string(toc_page_ + 1) + " / " + std::to_string(max_pages);
    int pw = font_.measure_width(pinfo, 32);
    font_.draw_text(canvas, (W - pw) / 2, H - 42, pinfo, 32, 0);
    if (toc_page_ > 0) font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 32, 0);
    if (toc_page_ + 1 < max_pages) {
        int nw = font_.measure_width("下一页 ›", 32);
        font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 32, 0);
    }
}

void ReaderView::render_image_viewer(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int nav_h = 72;
    const int bar_h = 112;
    const int bottom_h = nav_h + bar_h;
    const int view_h = H - bottom_h - 16;
    canvas.clear(255);

    std::string img_path;
    GrayImage gi;
    ImageFitMode fit_mode = viewer_fit_width_ ? ImageFitMode::FitWidth : ImageFitMode::Contain;
    int target_w = viewer_fit_width_ ? (W - 16) : (W - 24);
    int target_h = viewer_fit_width_ ? view_h : (H - bottom_h - 24);

    if (api_.fetch_image(book_.book_id, viewer_img_url_, img_path) &&
        load_eink_image(img_path, target_w, target_h, gi, fit_mode,
                        viewer_rotation_, true, viewer_high_contrast_)) {
        viewer_img_total_h_ = gi.height;
        int dx = (W - gi.width) / 2;
        if (gi.height <= view_h) {
            viewer_scroll_y_ = 0;
            int dy = (H - bottom_h - gi.height) / 2;
            canvas.blit_gray(dx, dy, gi.width, gi.height, gi.pixels.data());
        } else {
            int max_scroll = gi.height - view_h;
            viewer_scroll_y_ = std::clamp(viewer_scroll_y_, 0, max_scroll);
            int slice_h = std::min(view_h, gi.height - viewer_scroll_y_);
            const uint8_t* slice_ptr = gi.pixels.data() + static_cast<size_t>(viewer_scroll_y_) * gi.width;
            canvas.blit_gray(dx, 8, gi.width, slice_h, slice_ptr);
            // Crisp vertical scrollbar indicator on right edge for tall images
            int sb_h = std::max(36, view_h * view_h / gi.height);
            int sb_y = 8 + (view_h - sb_h) * viewer_scroll_y_ / std::max(1, max_scroll);
            canvas.fill_rect(W - 8, 8, 4, view_h, 210);
            canvas.fill_rect(W - 8, sb_y, 4, sb_h, 0);
        }
    } else {
        viewer_img_total_h_ = 0;
        std::string ph = "图片加载失败";
        int pw = font_.measure_width(ph, 34);
        font_.draw_text(canvas, (W - pw) / 2, (H - bottom_h) / 2, ph, 34, 0);
    }

    // Prev / Next image navigation strip
    int nav_y = H - bottom_h;
    canvas.fill_rect(0, nav_y, W, nav_h, 255);
    canvas.draw_hline(0, nav_y, W, 160);
    int total_imgs = std::max(1, static_cast<int>(viewer_img_urls_.size()));
    bool has_prev = (viewer_img_idx_ > 0);
    bool has_next = (viewer_img_idx_ + 1 < total_imgs);
    font_.draw_text(canvas, 44, nav_y + 48, "‹ 上一张", 30, has_prev ? 0 : 180);
    std::string cnt_str = "第 " + std::to_string(viewer_img_idx_ + 1) + " / " + std::to_string(total_imgs) + " 张";
    int cnt_w = font_.measure_width(cnt_str, 28);
    font_.draw_text(canvas, (W - cnt_w) / 2, nav_y + 48, cnt_str, 28, 40);
    int nxt_w = font_.measure_width("下一张 ›", 30);
    font_.draw_text(canvas, W - 44 - nxt_w, nav_y + 48, "下一张 ›", 30, has_next ? 0 : 180);

    // Crisp 5-column action bar: [ 左旋 ] | [ 右旋 ] | [ 适应宽度 ] | [ 增强对比 ] | [ 关闭 ]
    int bar_y = H - bar_h;
    int col_w = W / 5;
    canvas.fill_rect(0, bar_y, W, bar_h, 255);
    canvas.fill_rect(0, bar_y, W, 3, 0);
    for (int i = 1; i < 5; ++i) {
        canvas.fill_rect(col_w * i - 1, bar_y + 20, 2, bar_h - 40, 140);
    }

    const char* labels[5] = {"左旋", "右旋", "适应宽度", "增强对比", "关闭"};
    for (int i = 0; i < 5; ++i) {
        int cx = col_w * i;
        int cw = (i == 4) ? (W - cx) : col_w;
        bool active = (i == 2 && viewer_fit_width_) || (i == 3 && viewer_high_contrast_);
        if (active) {
            canvas.fill_rect(cx + 8, bar_y + 18, cw - 16, bar_h - 36, 0);
        }
        int tw = font_.measure_width(labels[i], 30);
        font_.draw_text(canvas, cx + (cw - tw) / 2, bar_y + 68, labels[i], 30, active ? 255 : 0);
    }
}

void ReaderView::open_book_search() {
    if (!pinyin_.ready()) pinyin_.init(cfg_.data_dir);
    panel_ = PanelMode::BookSearch;
    bs_kb_visible_ = true;
    bs_shift_on_ = false;
    dirty_ = true;
}

void ReaderView::update_bs_pinyin() {
    bs_cand_offset_ = 0;
    if (bs_chinese_mode_ && !bs_raw_pinyin_.empty()) {
        pinyin_.query(bs_raw_pinyin_, bs_seg_pinyin_, bs_candidates_, 48);
    } else {
        bs_seg_pinyin_.clear();
        bs_candidates_.clear();
    }
}

void ReaderView::run_book_search(bool hide_kb) {
    if (!bs_raw_pinyin_.empty()) {
        if (bs_chinese_mode_ && !bs_candidates_.empty()) {
            bs_query_ += bs_candidates_[0];
        } else {
            bs_query_ += bs_raw_pinyin_;
        }
        bs_raw_pinyin_.clear();
        bs_seg_pinyin_.clear();
        bs_candidates_.clear();
    }
    bs_page_ = 0;
    bs_status_.clear();
    if (bs_query_.empty()) {
        bs_hits_.clear();
        dirty_ = true;
        return;
    }

    std::string err;
    api_.search_in_book(book_.book_id, chapters_, bs_query_, bs_hits_, &err);
    if (bs_hits_.empty()) {
        bs_status_ = err.empty() ? ("本书未找到「" + bs_query_ + "」") : err;
    } else if (hide_kb) {
        bs_kb_visible_ = false;
    }
    dirty_ = true;
}

void ReaderView::handle_bs_keyboard_tap(int x, int y) {
    static const char* kRow0[10] = {"q","w","e","r","t","y","u","i","o","p"};
    static const char* kRow1[9]  = {"a","s","d","f","g","h","j","k","l"};
    static const char* kRow2[7]  = {"z","x","c","v","b","n","m"};

    auto pop_utf8 = [](std::string& s) {
        if (s.empty()) return;
        size_t i = s.size() - 1;
        while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
        s.erase(i);
    };

    const int W = display_.width();
    const int H = display_.height();
    const int kKbTop = H - 628;

    // 1. Candidate bar (6 large numbered candidates)
    if (y >= kKbTop && y < kKbTop + 104) {
        if (bs_candidates_.empty()) return;
        if (x < 48) {
            bs_cand_offset_ = std::max(0, bs_cand_offset_ - 6);
            dirty_ = true;
            return;
        }
        if (x > W - 48) {
            if (bs_cand_offset_ + 6 < static_cast<int>(bs_candidates_.size())) {
                bs_cand_offset_ += 6;
                dirty_ = true;
            }
            return;
        }
        int slot = (x - 48) * 6 / std::max(1, W - 96);
        int idx = bs_cand_offset_ + std::clamp(slot, 0, 5);
        if (idx < static_cast<int>(bs_candidates_.size())) {
            bs_query_ += bs_candidates_[static_cast<size_t>(idx)];
            bs_raw_pinyin_.clear();
            bs_seg_pinyin_.clear();
            bs_candidates_.clear();
            // Instant search as soon as a Chinese word is chosen!
            run_book_search(false);
        }
        return;
    }

    // 2. QWERTY rows
    if (y >= kKbTop + 108 && y < kKbTop + 494) {
        auto push_letter = [&](char c) {
            if (bs_chinese_mode_) {
                bs_raw_pinyin_.push_back(c);
                update_bs_pinyin();
                dirty_ = true;
            } else {
                if (bs_shift_on_ && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                bs_query_.push_back(c);
                if (bs_query_.size() >= 2) run_book_search(false);
                else dirty_ = true;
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
            int side_w = (W - 32 - 8 * 8) * 14 / 100;
            int left_end = 16 + side_w + 4;
            int right_start = W - 16 - side_w - 4;
            if (x < left_end) {
                if (bs_chinese_mode_) {
                    if (!bs_raw_pinyin_.empty()) { bs_query_ += bs_raw_pinyin_; bs_raw_pinyin_.clear(); }
                    bs_chinese_mode_ = false;
                    bs_shift_on_ = true;
                    update_bs_pinyin();
                } else {
                    bs_shift_on_ = !bs_shift_on_;
                }
                dirty_ = true;
            } else if (x >= right_start) {
                if (!bs_raw_pinyin_.empty()) {
                    bs_raw_pinyin_.pop_back();
                    update_bs_pinyin();
                    dirty_ = true;
                } else {
                    pop_utf8(bs_query_);
                    if (!bs_query_.empty()) run_book_search(false);
                    else { bs_hits_.clear(); bs_status_.clear(); dirty_ = true; }
                }
            } else {
                int mid_w = std::max(1, right_start - left_end);
                int col = std::clamp((x - left_end) * 7 / mid_w, 0, 6);
                push_letter(kRow2[col][0]);
            }
        }
        return;
    }

    // 3. Bottom action row: [中/英] [清空] [空格] [收起] [搜索]
    if (y >= kKbTop + 494) {
        if (x < W * 18 / 100) {
            if (!bs_raw_pinyin_.empty()) { bs_query_ += bs_raw_pinyin_; bs_raw_pinyin_.clear(); }
            bs_chinese_mode_ = !bs_chinese_mode_;
            if (bs_chinese_mode_) bs_shift_on_ = false;
            update_bs_pinyin();
            dirty_ = true;
        } else if (x < W * 33 / 100) {
            bs_query_.clear();
            bs_raw_pinyin_.clear();
            bs_hits_.clear();
            bs_status_.clear();
            update_bs_pinyin();
            dirty_ = true;
        } else if (x < W * 63 / 100) {
            if (bs_chinese_mode_ && !bs_candidates_.empty()) {
                bs_query_ += bs_candidates_[0];
                bs_raw_pinyin_.clear();
                update_bs_pinyin();
                run_book_search(false);
            } else {
                bs_query_.push_back(' ');
                dirty_ = true;
            }
        } else if (x < W * 79 / 100) {
            bs_kb_visible_ = false;
            dirty_ = true;
        } else {
            run_book_search(true);
        }
    }
}

void ReaderView::jump_to_search_hit(const BookSearchHit& hit) {
    int ch_idx = -1;
    for (int i = 0; i < static_cast<int>(chapters_.size()); ++i) {
        if (chapters_[static_cast<size_t>(i)].chapter_uid == hit.chapter_uid) {
            ch_idx = i;
            break;
        }
    }
    if (ch_idx < 0) return;

    // Save current reading position so user can 1-tap [‹ 返回原处] after inspecting search hit!
    jump_back_chapter_ = cur_chapter_pos_;
    jump_back_page_ = cur_page_;
    has_jump_back_ = true;

    panel_ = PanelMode::None;
    if (ch_idx != cur_chapter_pos_ || pages_.empty()) {
        if (!load_chapter(ch_idx, false, 0)) {
            dirty_ = true;
            return;
        }
    }

    // Locate the exact page containing the matched snippet/keyword
    int best_page = 0;
    int best_score = -1;
    std::string probe;
    if (!hit.keyword.empty()) {
        size_t pos = hit.snippet.find(hit.keyword);
        if (pos != std::string::npos) {
            size_t len = std::min<size_t>(hit.snippet.size() - pos, hit.keyword.size() + 18);
            probe = hit.snippet.substr(pos, len);
        }
    }
    for (int pi = 0; pi < static_cast<int>(pages_.size()); ++pi) {
        std::string page_txt;
        for (const auto& ln : pages_[static_cast<size_t>(pi)].lines) {
            for (char c : ln.text) {
                if (c != '\x01' && c != '\x02') page_txt.push_back(c);
            }
        }
        int score = 0;
        if (!probe.empty() && page_txt.find(probe) != std::string::npos) score = 3;
        else if (!hit.keyword.empty() && page_txt.find(hit.keyword) != std::string::npos) score = 2;
        if (score > best_score) {
            best_score = score;
            best_page = pi;
            if (score == 3) break;
        }
    }

    cur_page_ = std::clamp(best_page, 0, std::max(0, static_cast<int>(pages_.size()) - 1));
    turns_since_full_ = cfg_.full_refresh_every;
    update_sync_position();
    dirty_ = true;
}

void ReaderView::load_book_notes(bool force_reload) {
    if (notes_loaded_ && !force_reload) return;
    notes_status_.clear();
    notes_page_ = 0;
    std::string err;
    if (api_.fetch_book_notes(book_.book_id, chapters_, notes_, &err)) {
        notes_loaded_ = true;
        if (notes_.empty()) notes_status_ = "本书暂无个人划线或笔记";
    } else {
        notes_status_ = err.empty() ? "笔记加载失败" : err;
    }
}

void ReaderView::jump_to_note(const BookNoteItem& note) {
    BookSearchHit h;
    h.chapter_uid = note.chapter_uid;
    h.chapter_title = note.chapter_title;
    h.snippet = note.mark_text;
    // Use first ~24 bytes (UTF-8 safe) of mark_text as probe keyword for exact page lookup
    if (!note.mark_text.empty()) {
        size_t p = std::min<size_t>(note.mark_text.size(), 24);
        while (p < note.mark_text.size() && (static_cast<unsigned char>(note.mark_text[p]) & 0xC0) == 0x80) ++p;
        h.keyword = note.mark_text.substr(0, p);
    }
    jump_to_search_hit(h);
}

void ReaderView::render_book_search(Canvas& canvas) {
    static const char* kRow0[10] = {"q","w","e","r","t","y","u","i","o","p"};
    static const char* kRow1[9]  = {"a","s","d","f","g","h","j","k","l"};
    static const char* kRow2[7]  = {"z","x","c","v","b","n","m"};

    const int W = canvas.width();
    const int H = canvas.height();
    const int kb_top = H - 628;
    canvas.clear(255);

    // Top search bar
    font_.draw_text(canvas, 40, 74, "‹ 返回", 36, 0);
    int btn_w = 146;
    int btn_x = W - 40 - btn_w;
    int box_w = btn_x - 200 - 18;
    canvas.stroke_rect(200, 22, box_w, 72, 2, 0);
    std::string display_q = bs_query_;
    if (!bs_raw_pinyin_.empty()) display_q += (display_q.empty() ? "" : " ") + bs_raw_pinyin_;
    if (display_q.empty()) {
        font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "在《" + book_.title + "》中搜索...", 28, 95);
    } else {
        font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
    }

    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int sw = font_.measure_width("搜索", 34);
    font_.draw_text(canvas, btn_x + (btn_w - sw) / 2, 72, "搜索", 34, 255);
    canvas.fill_rect(0, 114, W, 3, 0);

    int per_page = bs_kb_visible_ ? std::max(2, (kb_top - 126) / 148) : std::max(4, (H - 236) / 148);
    if (bs_hits_.empty()) {
        std::string tip = !bs_status_.empty() ? bs_status_ : "输入关键词即可即时搜索全书（选词自动搜）";
        font_.draw_text_clipped(canvas, 48, 200, W - 96, tip, 30, 60);
    } else {
        size_t start = static_cast<size_t>(bs_page_ * per_page);
        size_t end = std::min(bs_hits_.size(), start + per_page);
        for (size_t i = start; i < end; ++i) {
            int row = static_cast<int>(i - start);
            int top = 122 + row * 148;
            const auto& h = bs_hits_[i];
            font_.draw_text_clipped(canvas, 48, top + 42, W - 96, h.chapter_title, 28, 0, true);
            // Wrap snippet cleanly into 2 crisp lines
            int max_w = W - 96;
            size_t pos = 0, split = 0;
            int cur_w = 0;
            while (pos < h.snippet.size()) {
                size_t prev = pos;
                uint32_t cp = utf8_next(h.snippet, pos);
                if (cp == 0) break;
                int adv = font_.get_glyph(cp, 26).advance_x;
                if (cur_w + adv > max_w && prev > 0) { split = prev; break; }
                cur_w += adv;
                split = pos;
            }
            if (split > 0 && split < h.snippet.size()) {
                font_.draw_text_clipped(canvas, 48, top + 84, max_w, h.snippet.substr(0, split), 26, 35);
                font_.draw_text_clipped(canvas, 48, top + 122, max_w, h.snippet.substr(split), 26, 35);
            } else {
                font_.draw_text_clipped(canvas, 48, top + 88, max_w, h.snippet, 26, 35);
            }
            canvas.draw_hline(48, top + 144, W - 96, 200);
        }
    }

    if (bs_kb_visible_) {
        const int top = kb_top;
        canvas.fill_rect(0, top, W, H - top, 240);
        canvas.fill_rect(0, top, W, 3, 0);

        // Candidate bar (6 large 38px numbered candidates, no black highlight)
        canvas.fill_rect(0, top + 3, W, 96, 255);
        font_.draw_text(canvas, 14, top + 68, "‹", 42, bs_cand_offset_ > 0 ? 0 : 180);
        font_.draw_text(canvas, W - 36, top + 68, "›", 42,
                        bs_cand_offset_ + 6 < static_cast<int>(bs_candidates_.size()) ? 0 : 180);
        int slot_w = (W - 96) / 6;
        for (int i = 0; i < 6; ++i) {
            size_t idx = static_cast<size_t>(bs_cand_offset_ + i);
            if (idx >= bs_candidates_.size()) break;
            int cx = 48 + i * slot_w;
            if (i > 0) canvas.draw_vline(cx, top + 20, 62, 190);
            std::string num = std::to_string(i + 1) + ".";
            int nw = font_.measure_width(num, 26);
            int cw = font_.measure_width(bs_candidates_[idx], 38);
            int sx = cx + std::max(6, (slot_w - (nw + 2 + cw)) / 2);
            font_.draw_text(canvas, sx, top + 66, num, 26, 70);
            font_.draw_text_clipped(canvas, sx + nw + 2, top + 68,
                                    std::max(40, cx + slot_w - (sx + nw + 2) - 4),
                                    bs_candidates_[idx], 38, 0);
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
        bool show_upper = (!bs_chinese_mode_ && bs_shift_on_);
        auto key_label = [&](const char* lower) -> std::string {
            if (show_upper && lower[0] >= 'a' && lower[0] <= 'z') {
                return std::string(1, static_cast<char>(lower[0] - 'a' + 'A'));
            }
            return std::string(lower);
        };

        int kw0 = (W - 32 - 9 * 8) / 10;
        for (int i = 0; i < 10; ++i) draw_key(16 + i * (kw0 + 8), top + 114, kw0, 114, key_label(kRow0[i]), 44);
        int kw1 = (W - 112 - 8 * 8) / 9;
        for (int i = 0; i < 9; ++i) draw_key(56 + i * (kw1 + 8), top + 242, kw1, 114, key_label(kRow1[i]), 44);
        int side_w = (W - 32 - 8 * 8) * 14 / 100;
        int kw2 = (W - 32 - 2 * side_w - 8 * 8) / 7;
        draw_key(16, top + 370, side_w, 114, "大写", 34, show_upper, true);
        int r2_x = 16 + side_w + 8;
        for (int i = 0; i < 7; ++i) draw_key(r2_x + i * (kw2 + 8), top + 370, kw2, 114, key_label(kRow2[i]), 44);
        int bk_x = r2_x + 7 * (kw2 + 8);
        draw_key(bk_x, top + 370, W - 16 - bk_x, 114, "退格", 34, false, true);

        int by = top + 498;
        int b0 = W * 16 / 100, b1 = W * 14 / 100, b2 = W * 30 / 100, b3 = W * 15 / 100;
        int x0 = 16, x1 = x0 + b0 + 10, x2 = x1 + b1 + 10, x3 = x2 + b2 + 10, x4 = x3 + b3 + 10;
        int b4 = W - 16 - x4;
        draw_key(x0, by, b0, 114, bs_chinese_mode_ ? "中/英" : "英/中", 36, false, true);
        draw_key(x1, by, b1, 114, "清空", 36, false, true);
        draw_key(x2, by, b2, 114, "空格", 36, false, false);
        draw_key(x3, by, b3, 114, "收起", 36, false, true);
        draw_key(x4, by, b4, 114, "搜索", 36, true, true);
    } else {
        canvas.draw_hline(0, H - 110, W, 140);
        int max_pages = std::max(1, static_cast<int>((bs_hits_.size() + per_page - 1) / per_page));
        std::string mid = "键盘  ·  共" + std::to_string(bs_hits_.size()) + "处  ·  " +
                          std::to_string(bs_page_ + 1) + "/" + std::to_string(max_pages);
        int mw = font_.measure_width(mid, 30);
        font_.draw_text(canvas, (W - mw) / 2, H - 42, mid, 30, 0);
        if (bs_page_ > 0) font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 32, 0);
        if (bs_page_ + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 32);
            font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 32, 0);
        }
    }
}

} // namespace wr
