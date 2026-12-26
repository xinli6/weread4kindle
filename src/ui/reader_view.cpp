#include "ui/reader_view.hpp"
#include "core/log.hpp"
#include "render/image.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace wr {

ReaderView::ReaderView(WeReadApi& api, SyncService& sync, FontEngine& font, AppConfig& cfg,
                       Display& display, Input& input)
    : api_(api), sync_(sync), font_(font), cfg_(cfg), display_(display), input_(input) {}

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

    BookProgress prog;
    int target_uid = book_.chapter_uid;
    int target_offset = book_.chapter_offset;
    if (api_.fetch_book_progress(book_.book_id, prog)) {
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

bool ReaderView::load_chapter(int chapter_list_idx, bool jump_to_end, int target_offset) {
    if (chapter_list_idx < 0 || chapter_list_idx >= static_cast<int>(chapters_.size())) return false;
    cur_chapter_pos_ = chapter_list_idx;
    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];

    std::string html, err;
    if (!api_.fetch_chapter_content(book_.book_id, ch.chapter_uid, book_.format, html, &err)) {
        error_msg_ = "章节加载失败: " + err;
        pages_.clear();
        dirty_ = true;
        return false;
    }
    error_msg_.clear();
    cur_blocks_ = Paginator::html_to_blocks(html, book_.book_id);
    for (auto& blk : cur_blocks_) {
        if (blk.kind == ContentBlock::Kind::Image && !blk.image_url.empty()) {
            std::string img_path;
            if (api_.fetch_image(book_.book_id, blk.image_url, img_path)) {
                if (blk.orig_w <= 0 || blk.orig_h <= 0) {
                    probe_image_size(img_path, blk.orig_w, blk.orig_h);
                }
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

void ReaderView::start_background_download() {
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
    dl_thread_ = std::thread([this, book_copy, chs_copy]() {
        api_.download_full_book(book_copy, chs_copy, [this](int done, int total, const std::string&) {
            dl_done_.store(done);
            dl_total_.store(total);
            return !dl_cancel_.load();
        });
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

    // ---- 0. Full-Screen Image Viewer (with 90° rotation) ----
    if (panel_ == PanelMode::ImageViewer) {
        if (ev.type == EventType::Tap) {
            const int H = display_.height();
            const int W = display_.width();
            if (ev.y >= H - 124 && ev.x < W / 2) {
                viewer_rotation_ = (viewer_rotation_ + 90) % 360;
                dirty_ = true;
                return ReaderAction::None;
            }
            // Tap [关闭] or anywhere on the image -> exit image viewer with clean full refresh
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle || ev.type == EventType::NextPage ||
            ev.type == EventType::PrevPage) {
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        return ReaderAction::None;
    }

    // ---- 1. TOC Overlay ----
    if (panel_ == PanelMode::Toc) {
        const int W = display_.width();
        const int H = display_.height();
        int toc_per_page = std::max(8, (H - 232) / 120);
        int max_toc_pages = std::max(1, static_cast<int>((chapters_.size() + toc_per_page - 1) / toc_per_page));
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (toc_page_ > 0) { --toc_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < 114) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
            if (ev.y > H - 114) {
                if (ev.x < W / 3 && toc_page_ > 0) { --toc_page_; dirty_ = true; }
                else if (ev.x > (W * 2) / 3 && toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
                return ReaderAction::None;
            }
            int row = (ev.y - 122) / 120;
            if (row >= 0 && row < toc_per_page) {
                int idx = toc_page_ * toc_per_page + row;
                if (idx < static_cast<int>(chapters_.size())) {
                    panel_ = PanelMode::None;
                    load_chapter(idx, false);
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
                if (ev.x < 240) { close_book(); return ReaderAction::BackToShelf; }
                if (ev.x >= W - 352 && ev.x < W - 172) { start_background_download(); }
                else if (ev.x >= W - 172) { update_sync_position(); sync_.sync_now(now); dirty_ = true; }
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
            int col = ev.x * 4 / W;
            int toc_per_page = std::max(8, (H - 232) / 120);
            if (col == 0) { panel_ = PanelMode::Toc; toc_page_ = cur_chapter_pos_ / toc_per_page; dirty_ = true; }
            else if (col == 1) { panel_ = PanelMode::Brightness; dirty_ = true; }
            else if (col == 2) { panel_ = PanelMode::Typography; dirty_ = true; }
            else if (col == 3) { panel_ = PanelMode::None; turns_since_full_ = cfg_.full_refresh_every; dirty_ = true; }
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
        // Check if user tapped on an illustration to open full-screen ImageViewer
        if (!pages_.empty() && cur_page_ >= 0 && cur_page_ < static_cast<int>(pages_.size())) {
            const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
            for (const auto& img : pg.images) {
                if (ev.x >= img.x - 16 && ev.x <= img.x + img.max_w + 16 &&
                    ev.y >= img.y - 16 && ev.y <= img.y + img.max_h + 16) {
                    viewer_img_url_ = img.url;
                    viewer_rotation_ = 0;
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

    font_.draw_text(canvas, 44, 70, "‹ 书架", 32, 0);
    int tw = std::min(440, font_.measure_width(book_.title, 30));
    font_.draw_text_clipped(canvas, (W - tw) / 2, 70, 440, book_.title, 30, 0);

    int cached_cnt = api_.count_cached_chapters(book_.book_id, chapters_);
    std::string dl_txt;
    if (dl_active_.load()) {
        dl_txt = "下载 " + std::to_string(dl_done_.load()) + "/" + std::to_string(dl_total_.load());
    } else if (cached_cnt >= static_cast<int>(chapters_.size()) && !chapters_.empty()) {
        dl_txt = "已离线";
    } else {
        dl_txt = "下载整本";
    }
    int dl_x = W - 346;
    canvas.stroke_rect(dl_x, 28, 156, 54, 2, 60);
    int dw = font_.measure_width(dl_txt, 24);
    font_.draw_text(canvas, dl_x + (156 - dw) / 2, 64, dl_txt, 24, 0);

    int sync_x = W - 172;
    canvas.stroke_rect(sync_x, 28, 126, 54, 2, 60);
    int sw = font_.measure_width("同步", 24);
    font_.draw_text(canvas, sync_x + (126 - sw) / 2, 64, "同步", 24, 0);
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

    // 4 clean official E-Ink bottom tabs (pure black, bold size)
    const char* tabs[4] = {"目录", "亮度", "Aa 排版", "刷新"};
    int col_w = W / 4;
    for (int i = 0; i < 4; ++i) {
        int tw = font_.measure_width(tabs[i], 32);
        font_.draw_text(canvas, i * col_w + (col_w - tw) / 2, top + 190, tabs[i], 32, 0);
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

void ReaderView::render_toc_overlay(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    int toc_per_page = std::max(8, (H - 232) / 120);

    font_.draw_text(canvas, 56, 78, "目录", 44, 0);
    int cw = font_.measure_width("关闭", 34);
    font_.draw_text(canvas, W - 56 - cw, 76, "关闭", 34, 0);
    canvas.fill_rect(0, 112, W, 3, 0);

    size_t start = static_cast<size_t>(toc_page_ * toc_per_page);
    size_t end = std::min(chapters_.size(), start + toc_per_page);
    for (size_t i = start; i < end; ++i) {
        int row = static_cast<int>(i - start);
        int top = 122 + row * 120;
        bool is_cur = (static_cast<int>(i) == cur_chapter_pos_);
        if (is_cur) {
            canvas.fill_rect(36, top + 8, W - 72, 102, 232);
            canvas.fill_rect(36, top + 8, 8, 102, 0);
        }
        bool cached = api_.is_chapter_cached(book_.book_id, chapters_[i].chapter_uid);
        int text_max_w = cached ? (W - 220) : (W - 120);
        font_.draw_text_clipped(canvas, 64, top + 74, text_max_w, chapters_[i].title, 36, 0);
        if (cached) {
            int lw = font_.measure_width("已缓存", 26);
            font_.draw_text(canvas, W - 56 - lw, top + 72, "已缓存", 26, 60);
        }
        canvas.draw_hline(56, top + 118, W - 112, 200);
    }

    canvas.draw_hline(0, H - 110, W, 140);
    int max_pages = std::max(1, static_cast<int>((chapters_.size() + toc_per_page - 1) / toc_per_page));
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
    const int bar_h = 116;
    canvas.clear(255);

    std::string img_path;
    GrayImage gi;
    if (api_.fetch_image(book_.book_id, viewer_img_url_, img_path) &&
        load_eink_image(img_path, W - 24, H - bar_h - 24, gi, ImageFitMode::Contain, viewer_rotation_, true)) {
        int dx = (W - gi.width) / 2;
        int dy = (H - bar_h - gi.height) / 2;
        canvas.blit_gray(dx, dy, gi.width, gi.height, gi.pixels.data());
    } else {
        std::string ph = "图片加载失败";
        int pw = font_.measure_width(ph, 34);
        font_.draw_text(canvas, (W - pw) / 2, (H - bar_h) / 2, ph, 34, 0);
    }

    // Crisp bottom action bar: [ 旋转 90° ] | [ 关闭 ]
    int bar_y = H - bar_h;
    canvas.fill_rect(0, bar_y, W, bar_h, 255);
    canvas.fill_rect(0, bar_y, W, 3, 0);
    canvas.fill_rect(W / 2 - 1, bar_y + 20, 2, bar_h - 40, 140);

    std::string rot_lbl = (viewer_rotation_ == 0)
        ? "旋转 90°"
        : ("旋转 90° (" + std::to_string(viewer_rotation_) + "°)");
    int rw = font_.measure_width(rot_lbl, 34);
    font_.draw_text(canvas, (W / 2 - rw) / 2, bar_y + 72, rot_lbl, 34, 0);

    int cw = font_.measure_width("关闭", 34);
    font_.draw_text(canvas, W / 2 + (W / 2 - cw) / 2, bar_y + 72, "关闭", 34, 0);
}

} // namespace wr
