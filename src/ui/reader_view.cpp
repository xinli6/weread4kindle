#include "ui/reader_view.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "render/qrcode.hpp"
#include "render/image.hpp"
#include "render/pdf_writer.hpp"
#include "render/builtin_bg_assets.inc"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace wr {

ReaderView::ReaderView(WeReadApi& api, DictService& dict, DownloadManager& download_mgr, SyncService& sync, FontEngine& font,
                       PinyinEngine& pinyin, AppConfig& cfg, Display& display, Input& input)
    : api_(api), dict_(dict), download_mgr_(download_mgr), sync_(sync), font_(font), pinyin_(pinyin),
      cfg_(cfg), display_(display), input_(input), bs_kb_(pinyin, font), th_kb_(pinyin, font) {
    bs_kb_.configure("搜索", "收起", false);
    th_kb_.configure("发布", "，", true);
}

ReaderView::~ReaderView() = default;

bool ReaderView::open_book(const BookItem& book) {
    book_ = book;
    chapters_.clear();
    pages_.clear();
    cur_blocks_.clear();
    cur_chapter_pos_ = 0;
    cur_page_ = 0;
    panel_ = PanelMode::None;
    toc_top_only_ = false;
    toc_collapsed_groups_.clear();
    toc_tab_ = TocTab::Chapters;
    notes_.clear();
    notes_loaded_ = false;
    notes_page_ = 0;
    notes_status_.clear();
    bookmarks_.clear();
    bookmarks_synced_ = false;
    bookmarks_page_ = 0;
    load_bookmarks();
    bs_query_.clear();
    bs_kb_.reset();
    bs_fast_kb_dirty_ = false;
    th_fast_kb_dirty_ = false;
    bs_hits_.clear();
    bs_status_.clear();
    bs_page_ = 0;
    bs_active_hit_idx_ = -1;
    bs_highlight_query_.clear();
    bs_kb_visible_ = true;
    dict_query_.clear();
    dict_results_.clear();
    dict_tab_idx_ = 0;
    dict_page_ = 0;
    dict_wrapped_lines_.clear();
    has_jump_back_ = false;
    jump_back_chapter_ = 0;
    jump_back_page_ = 0;
    page_chars_.clear();
    page_plain_text_.clear();
    page_chars_chapter_ = -1;
    page_chars_page_ = -1;
    sel_active_ = false;
    sel_dragging_ = false;
    sel_menu_open_ = false;
    sel_fast_drag_dirty_ = false;
    input_.set_direct_drag_mode(false);
    sel_anchor_ = -1;
    sel_end_ = -1;
    sel_prev_end_ = -1;
    pending_font_download_idx_ = -1;
    turns_since_full_ = 0;
    last_rendered_dl_done_ = -1;
    last_rendered_dl_book_.clear();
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
    } else {
        // Offline fallback: resume exact last locally-read position from sync_queue.json if present
        int q_uid = 0, q_off = 0, q_pct = 0;
        if (sync_.get_queued_position(book_.book_id, q_uid, q_off, q_pct)) {
            target_uid = q_uid;
            target_offset = q_off;
            book_.progress_pct = q_pct;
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

    // Load existing highlights/notes so underlines render right inside the book text
    load_book_notes(false);

    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
    std::string snippet = pages_.empty() || pages_[cur_page_].lines.empty() ? "" : pages_[cur_page_].lines[0].text;
    sync_.start_reading(book_.book_id, ch.chapter_uid, ch.chapter_idx, target_offset, book_.progress_pct, snippet);

    cfg_.last_book_id = book_.book_id;
    cfg_.save();
    return true;
}

void ReaderView::close_book() {
    if (dict_wifi_) dict_wifi_->stop();
    // Do NOT stop background downloads! DownloadManager continues downloading after returning to Shelf.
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
    // Filter out publisher transparent spacer PNGs (e.g. CSS bleed-pic shims) and probe cached image sizes.
    // Removing leading spacer PNGs before pagination also lets chapter-title deduplication work cleanly!
    {
        std::vector<ContentBlock> filtered;
        filtered.reserve(cur_blocks_.size());
        bool seen_body_text = false;
        for (size_t i = 0; i < cur_blocks_.size(); ++i) {
            auto& blk = cur_blocks_[i];
            if (blk.kind == ContentBlock::Kind::Image && !blk.image_url.empty()) {
                std::string img_path = api_.cached_image_path(book_.book_id, blk.image_url);
                // Detect publisher front-cover placeholders (e.g. device_phone_frontcover.jpg -> 404 on CDN)
                std::string low_url = blk.image_url;
                for (char& c : low_url) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                bool is_cover_placeholder = (low_url.find("frontcover") != std::string::npos) ||
                                            (cur_chapter_pos_ == 0 && (ch.title == "封面" || ch.title == "Cover"));
                // For leading decorative/spacer images before any body text, fetch once if online to inspect
                if (img_path.empty() && ((!seen_body_text && i < 3) || is_cover_placeholder)) {
                    api_.fetch_image(book_.book_id, blk.image_url, img_path);
                }
                // Fallback to book's HD cover art when chapter cover placeholder 404s on WeRead CDN
                if (img_path.empty() && is_cover_placeholder && !book_.cover_url.empty()) {
                    if (!api_.fetch_cover(book_.book_id, book_.cover_url, img_path, true)) {
                        img_path = api_.cached_cover_path(book_.book_id, true);
                    }
                    if (!img_path.empty()) {
                        blk.image_url = "__book_cover__";
                        log_info("ReaderView", "Substituted HD book cover for missing cover placeholder");
                    }
                }
                if (!img_path.empty()) {
                    if (is_transparent_spacer_image(img_path)) {
                        log_info("ReaderView", "Skipped transparent spacer PNG: " + blk.image_url);
                        continue;
                    }
                    int iw = 0, ih = 0;
                    if (probe_image_size(img_path, iw, ih) && iw > 0 && ih > 0) {
                        blk.orig_w = iw;
                        blk.orig_h = ih;
                        blk.dims_probed = true;
                    }
                }
            } else if (blk.kind == ContentBlock::Kind::Paragraph && !blk.text.empty()) {
                seen_body_text = true;
            }
            filtered.push_back(std::move(blk));
        }
        cur_blocks_ = std::move(filtered);
    }
    repaginate_current();

    if (jump_to_end && !pages_.empty()) {
        cur_page_ = static_cast<int>(pages_.size()) - 1;
    } else if (target_offset > 0 && !pages_.empty()) {
        cur_page_ = static_cast<int>(pages_.size()) - 1;
        for (size_t i = 0; i < pages_.size(); ++i) {
            if (static_cast<int>(pages_[i].end_char_offset) > target_offset) {
                cur_page_ = static_cast<int>(i);
                break;
            }
        }
    } else {
        cur_page_ = 0;
    }

    dirty_ = true;
    // Do NOT call synchronous prefetch_next_chapter() here — if offline or on slow Wi-Fi,
    // fetching Chapter N+2 synchronously before rendering Chapter N+1 stalls page turns for 10+ seconds!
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
    page_chars_chapter_ = -1;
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
    auto st = download_mgr_.status_for(book_.book_id);
    if (st.state == BookDownloadStatus::State::Downloading ||
        st.state == BookDownloadStatus::State::Queued) {
        download_mgr_.cancel_book(book_.book_id);
        toast_msg_ = "正在取消下载...";
        panel_ = PanelMode::None;
        dirty_ = true;
        return;
    }
    if (chapters_.empty()) return;

    if (download_mgr_.enqueue(book_, chapters_, force_refresh)) {
        auto sum = download_mgr_.active_summary();
        if (sum.active && sum.book_id != book_.book_id) {
            toast_msg_ = "已加入后台下载队列";
        } else {
            toast_msg_ = "开始后台离线下载";
        }
    }
    // Close menu immediately so user keeps reading (or returns to Shelf) while downloading!
    panel_ = PanelMode::None;
    dirty_ = true;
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

    // 1. Background dictionary download progress & completion notices
    std::string dict_notice;
    if (dict_.pop_download_notice(dict_notice)) {
        toast_msg_ = dict_notice;
        dict_catalog_ = dict_.list_catalog();
        dict_local_items_ = dict_.list_local_dicts();
        if (panel_ == PanelMode::DictManager) dirty_ = true;
        else footer_dirty_ = true;
    } else {
        auto dp = dict_.download_progress();
        if (dp.revision != last_dict_dl_rev_) {
            last_dict_dl_rev_ = dp.revision;
            if (panel_ == PanelMode::DictManager) dirty_ = true;
            else if (panel_ == PanelMode::None) footer_dirty_ = true;
        }
    }

    // 2. Wi-Fi dictionary upload server live status
    if (panel_ == PanelMode::DictWifiUpload && dict_wifi_) {
        auto ws = dict_wifi_->status();
        if (ws.revision != last_wifi_rev_) {
            last_wifi_rev_ = ws.revision;
            dirty_ = true;
        }
    }

    std::string done_bid, notice_msg;
    if (download_mgr_.pop_notice(done_bid, notice_msg)) {
        toast_msg_ = notice_msg;
        last_rendered_dl_done_ = -1;
        last_rendered_dl_book_.clear();
        footer_dirty_ = true;
        return;
    }
    auto sum = download_mgr_.active_summary();
    if (sum.active) {
        if (sum.done != last_rendered_dl_done_ || sum.book_id != last_rendered_dl_book_) {
            last_rendered_dl_done_ = sum.done;
            last_rendered_dl_book_ = sum.book_id;
            footer_dirty_ = true;
        }
    } else if (last_rendered_dl_done_ >= 0) {
        last_rendered_dl_done_ = -1;
        last_rendered_dl_book_.clear();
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
        const int view_w = W - 16;
        const int view_h = nav_y - 16;

        auto close_viewer = [&]() {
            panel_ = PanelMode::None;
            viewer_cached_img_ = GrayImage{};
            viewer_cache_key_.clear();
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
        };

        auto step_image = [&](int delta) -> bool {
            int next_idx = viewer_img_idx_ + delta;
            if (next_idx >= 0 && next_idx < static_cast<int>(viewer_img_urls_.size())) {
                viewer_img_idx_ = next_idx;
                viewer_img_url_ = viewer_img_urls_[static_cast<size_t>(viewer_img_idx_)];
                viewer_rotation_ = 0;
                viewer_fit_width_ = false;
                viewer_zoom_pct_ = 100;
                viewer_scroll_x_ = 0;
                viewer_scroll_y_ = 0;
                viewer_center_pan_ = false;
                viewer_img_total_w_ = 0;
                viewer_img_total_h_ = 0;
                dirty_ = true;
                return true;
            }
            return false;
        };

        auto pan_xy = [&](int dx_sign, int dy_sign) -> bool {
            int max_sx = std::max(0, viewer_img_total_w_ - view_w);
            int max_sy = std::max(0, viewer_img_total_h_ - view_h);
            int step_x = std::max(140, view_w * 55 / 100);
            int step_y = std::max(140, view_h * 55 / 100);
            int nx = std::clamp(viewer_scroll_x_ + dx_sign * step_x, 0, max_sx);
            int ny = std::clamp(viewer_scroll_y_ + dy_sign * step_y, 0, max_sy);
            if (nx != viewer_scroll_x_ || ny != viewer_scroll_y_) {
                viewer_scroll_x_ = nx;
                viewer_scroll_y_ = ny;
                dirty_ = true;
                return true;
            }
            return false;
        };

        auto scroll_or_step = [&](int delta) {
            int max_sy = std::max(0, viewer_img_total_h_ - view_h);
            int step = std::max(120, view_h * 75 / 100);
            if ((viewer_fit_width_ || viewer_zoom_pct_ > 100) && max_sy > 0) {
                if (delta > 0 && viewer_scroll_y_ < max_sy) {
                    viewer_scroll_y_ = std::min(max_sy, viewer_scroll_y_ + step);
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

        // 4-way swipe panning when zoomed / tall; otherwise flip prev/next image
        if (ev.type == EventType::SwipeUp) {
            pan_xy(0, 1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::SwipeDown) {
            pan_xy(0, -1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::SwipeLeft) {
            if (viewer_zoom_pct_ > 100 && viewer_img_total_w_ > view_w) {
                pan_xy(1, 0);
            } else {
                scroll_or_step(1);
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::SwipeRight) {
            if (viewer_zoom_pct_ > 100 && viewer_img_total_w_ > view_w) {
                pan_xy(-1, 0);
            } else {
                scroll_or_step(-1);
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage) {
            scroll_or_step(-1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::NextPage) {
            scroll_or_step(1);
            return ReaderAction::None;
        }
        if (ev.type == EventType::MenuToggle) {
            close_viewer();
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y >= bar_y) {
                // Bottom 5-column action bar: [ 适应宽度 ] | [ 1.5x ] | [ 2x ] | [ 增强对比 ] | [ 关闭 ]
                int col = std::clamp(ev.x * 5 / W, 0, 4);
                if (col == 0) {
                    viewer_fit_width_ = !viewer_fit_width_;
                    viewer_zoom_pct_ = 100;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = false;
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 1) {
                    viewer_zoom_pct_ = (viewer_zoom_pct_ == 150) ? 100 : 150;
                    viewer_fit_width_ = false;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = (viewer_zoom_pct_ > 100);
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 2) {
                    viewer_zoom_pct_ = (viewer_zoom_pct_ == 200) ? 100 : 200;
                    viewer_fit_width_ = false;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = (viewer_zoom_pct_ > 100);
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 3) {
                    viewer_high_contrast_ = !viewer_high_contrast_;
                    dirty_ = true;
                    return ReaderAction::None;
                }
                // col == 4: [关闭]
                close_viewer();
                return ReaderAction::None;
            }
            if (ev.y >= nav_y) {
                // Upper strip: [ ‹ 上一张 ] [ ↺ 左旋 ]   第 X / Y 张   [ ↻ 右旋 ] [ 下一张 › ]
                if (ev.x < W * 23 / 100) {
                    step_image(-1);
                } else if (ev.x < W * 38 / 100) {
                    viewer_rotation_ = (viewer_rotation_ + 270) % 360;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = (viewer_zoom_pct_ > 100);
                    dirty_ = true;
                } else if (ev.x > W * 77 / 100) {
                    step_image(1);
                } else if (ev.x > W * 62 / 100) {
                    viewer_rotation_ = (viewer_rotation_ + 90) % 360;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = (viewer_zoom_pct_ > 100);
                    dirty_ = true;
                }
                return ReaderAction::None;
            }
            // When zoomed > 100%, tapping top/bottom/left/right edges pans smoothly
            if (viewer_zoom_pct_ > 100) {
                if (ev.y < view_h * 24 / 100) { pan_xy(0, -1); return ReaderAction::None; }
                if (ev.y > view_h * 76 / 100) { pan_xy(0, 1); return ReaderAction::None; }
                if (ev.x < W * 24 / 100) { pan_xy(-1, 0); return ReaderAction::None; }
                if (ev.x > W * 76 / 100) { pan_xy(1, 0); return ReaderAction::None; }
                return ReaderAction::None;
            }
            // In FitWidth tall-image mode, tapping top/bottom 28% scrolls up/down
            if (viewer_fit_width_ && viewer_img_total_h_ > view_h) {
                if (ev.y < view_h * 28 / 100) { scroll_or_step(-1); return ReaderAction::None; }
                if (ev.y > view_h * 72 / 100) { scroll_or_step(1); return ReaderAction::None; }
            }
            // Tapping left/right edge flips prev/next; tapping center closes viewer
            if (ev.x < W * 22 / 100 && step_image(-1)) return ReaderAction::None;
            if (ev.x > W * 78 / 100 && step_image(1)) return ReaderAction::None;
            close_viewer();
            return ReaderAction::None;
        }
        return ReaderAction::None;
    }

    // ---- 0c. Book Detail / Synopsis Overlay (opened by tapping top-bar book title) ----
    if (panel_ == PanelMode::BookDetail) {
        const int W = display_.width();
        const int H = display_.height();
        const int intro_top = 580;
        const int intro_per_page = std::max(4, (H - intro_top - 84) / 48);
        const int max_pages = std::max(1, static_cast<int>((detail_intro_lines_.size() + intro_per_page - 1) / intro_per_page));

        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft || ev.type == EventType::SwipeUp) {
            if (detail_intro_page_ + 1 < max_pages) { ++detail_intro_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight || ev.type == EventType::SwipeDown) {
            if (detail_intro_page_ > 0) { --detail_intro_page_; dirty_ = true; }
            else { panel_ = PanelMode::None; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < 114) {
                if (ev.x < 280) { panel_ = PanelMode::None; dirty_ = true; }
                else if (ev.x > W - 260) { panel_ = PanelMode::Toc; jump_toc_to_current(); dirty_ = true; }
                return ReaderAction::None;
            }
            if (max_pages > 1 && ev.y > H - 96) {
                if (ev.x < W / 2 && detail_intro_page_ > 0) { --detail_intro_page_; dirty_ = true; }
                else if (ev.x >= W / 2 && detail_intro_page_ + 1 < max_pages) { ++detail_intro_page_; dirty_ = true; }
                return ReaderAction::None;
            }
        }
        return ReaderAction::None;
    }

    // ---- 1. TOC & My Book Notes Overlay (official E-Ink tabs: 目录 | 笔记) ----
    if (panel_ == PanelMode::Toc) {
        const int W = display_.width();
        const int H = display_.height();
        int toc_per_page = std::max(8, (H - 232) / 120);
        int notes_per_page = std::max(4, (H - 232) / 200);
        int bm_per_page = std::max(5, (H - 232) / 168);
        auto visible = build_visible_toc();
        int max_toc_pages = std::max(1, static_cast<int>((visible.size() + toc_per_page - 1) / toc_per_page));
        int max_notes_pages = std::max(1, static_cast<int>((notes_.size() + notes_per_page - 1) / notes_per_page));
        int max_bm_pages = std::max(1, static_cast<int>((bookmarks_.size() + bm_per_page - 1) / bm_per_page));
        if (toc_page_ >= max_toc_pages) toc_page_ = max_toc_pages - 1;
        if (notes_page_ >= max_notes_pages) notes_page_ = max_notes_pages - 1;
        if (bookmarks_page_ >= max_bm_pages) bookmarks_page_ = max_bm_pages - 1;

        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (toc_tab_ == TocTab::Notes) {
                if (notes_page_ + 1 < max_notes_pages) { ++notes_page_; dirty_ = true; }
            } else if (toc_tab_ == TocTab::Bookmarks) {
                if (bookmarks_page_ + 1 < max_bm_pages) { ++bookmarks_page_; dirty_ = true; }
            } else {
                if (toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (toc_tab_ == TocTab::Notes) {
                if (notes_page_ > 0) { --notes_page_; dirty_ = true; }
            } else if (toc_tab_ == TocTab::Bookmarks) {
                if (bookmarks_page_ > 0) { --bookmarks_page_; dirty_ = true; }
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
            // Top bar (y < 114): [目录] [书签] [笔记]  ...  [操作] [操作] [关闭]
            if (ev.y < 114) {
                int x_close = W - 36 - 96;
                int x_cur   = x_close - 14 - 124;
                int x_mode  = x_cur - 14 - 156;
                if (ev.x < 146) {
                    if (toc_tab_ != TocTab::Chapters) { toc_tab_ = TocTab::Chapters; dirty_ = true; }
                } else if (ev.x >= 146 && ev.x < 306) {
                    if (toc_tab_ != TocTab::Bookmarks) {
                        toc_tab_ = TocTab::Bookmarks;
                        if (!bookmarks_synced_) sync_cloud_bookmarks(false);
                        dirty_ = true;
                    }
                } else if (ev.x >= 306 && ev.x < 476) {
                    toc_tab_ = TocTab::Notes;
                    if (!notes_loaded_) load_book_notes(false);
                    dirty_ = true;
                } else if (ev.x >= x_close - 10) {
                    panel_ = PanelMode::None;
                    dirty_ = true;
                } else if (toc_tab_ == TocTab::Notes) {
                    int x_n_cur  = x_close - 14 - 104;
                    int x_n_mode = x_n_cur - 12 - 118;
                    int x_n_pdf  = x_n_mode - 12 - 142;
                    if (ev.x >= x_n_cur - 6 && ev.x < x_close - 10) {
                        load_book_notes(true);
                        dirty_ = true;
                    } else if (ev.x >= x_n_mode - 6 && ev.x < x_n_cur - 6) {
                        notes_sort_by_time_ = !notes_sort_by_time_;
                        sort_book_notes();
                        notes_page_ = 0;
                        dirty_ = true;
                    } else if (ev.x >= x_n_pdf - 6 && ev.x < x_n_mode - 6) {
                        export_notes_to_pdf();
                        dirty_ = true;
                    }
                } else if (toc_tab_ == TocTab::Bookmarks) {
                    if (ev.x >= x_cur - 8 && ev.x < x_close - 10) {
                        toggle_current_bookmark();
                        bookmarks_page_ = 0;
                        dirty_ = true;
                    } else if (ev.x >= x_mode - 8 && ev.x < x_cur - 8) {
                        sync_cloud_bookmarks(true);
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
                if (toc_tab_ == TocTab::Notes) {
                    if (ev.x < W / 3 && notes_page_ > 0) { --notes_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && notes_page_ + 1 < max_notes_pages) { ++notes_page_; dirty_ = true; }
                } else if (toc_tab_ == TocTab::Bookmarks) {
                    if (ev.x < W / 3 && bookmarks_page_ > 0) { --bookmarks_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && bookmarks_page_ + 1 < max_bm_pages) { ++bookmarks_page_; dirty_ = true; }
                } else {
                    if (ev.x < W / 3 && toc_page_ > 0) { --toc_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && toc_page_ + 1 < max_toc_pages) { ++toc_page_; dirty_ = true; }
                }
                return ReaderAction::None;
            }
            if (toc_tab_ == TocTab::Notes) {
                int row = (ev.y - 122) / 200;
                if (row >= 0 && row < notes_per_page) {
                    size_t idx = static_cast<size_t>(notes_page_ * notes_per_page + row);
                    if (idx < notes_.size()) {
                        jump_to_note(notes_[idx]);
                    }
                }
                return ReaderAction::None;
            }
            if (toc_tab_ == TocTab::Bookmarks) {
                int row = (ev.y - 122) / 168;
                if (row >= 0 && row < bm_per_page) {
                    size_t idx = static_cast<size_t>(bookmarks_page_ * bm_per_page + row);
                    if (idx < bookmarks_.size()) {
                        if (ev.x >= W - 156) {
                            std::string bid = bookmarks_[idx].bookmark_id;
                            bookmarks_.erase(bookmarks_.begin() + static_cast<ptrdiff_t>(idx));
                            save_bookmarks();
                            if (!bid.empty()) api_.remove_bookmark(bid);
                            dirty_ = true;
                        } else {
                            jump_to_bookmark(bookmarks_[idx]);
                        }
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

    // ---- 3. Half-screen "Aa" Typography Panel (anchored at H - 620) ----
    if (panel_ == PanelMode::Typography) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 620;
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
            } else if (ev.y >= top + 370 && ev.y < top + 490) {
                if (fonts_.empty()) fonts_ = api_.list_fonts();
                font_page_ = 0;
                panel_ = PanelMode::FontPicker;
                dirty_ = true;
            } else if (ev.y >= top + 490) {
                load_bg_options();
                bg_page_ = 0;
                panel_ = PanelMode::BgPicker;
                dirty_ = true;
            }
        }
        return ReaderAction::None;
    }

    // ---- 3b. Half-screen Reading Background Color & Image Picker (anchored at H - 668) ----
    if (panel_ == PanelMode::BgPicker) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 668;
        constexpr int kBgPerPage = 4;
        int max_pages = std::max(1, static_cast<int>((bg_options_.size() + kBgPerPage - 1) / kBgPerPage));

        if (ev.type == EventType::MenuToggle) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (bg_page_ + 1 < max_pages) { ++bg_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (bg_page_ > 0) { --bg_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < top) { panel_ = PanelMode::None; dirty_ = true; return ReaderAction::None; }
            // Header: [‹ 返回排版] | 阅读背景 | [Wi-Fi 传图] [完成]
            if (ev.y < top + 84) {
                if (ev.x < 260) { panel_ = PanelMode::Typography; dirty_ = true; }
                else if (ev.x >= W - 340 && ev.x < W - 150) { open_bg_wifi_upload(); }
                else if (ev.x >= W - 150) { panel_ = PanelMode::None; dirty_ = true; }
                return ReaderAction::None;
            }
            // Row 1: 4 solid background shade pills (y: top+96 .. top+184)
            if (ev.y >= top + 96 && ev.y < top + 188 && ev.x >= 180 && ev.x <= W - 48) {
                static const int kShades[4] = {255, 242, 230, 216};
                int seg = std::clamp((ev.x - 180) * 4 / std::max(1, W - 228), 0, 3);
                cfg_.bg_gray = kShades[seg];
                cfg_.bg_image.clear();
                cfg_.dark_mode = false;
                cfg_.save();
                dirty_ = true;
                return ReaderAction::None;
            }
            // Footer pager (y > H - 78)
            if (ev.y > H - 78) {
                if (ev.x < W / 3 && bg_page_ > 0) { --bg_page_; dirty_ = true; }
                else if (ev.x > (W * 2) / 3 && bg_page_ + 1 < max_pages) { ++bg_page_; dirty_ = true; }
                return ReaderAction::None;
            }
            // Background image list rows (y: top+204 + row * 94, 4 per page)
            int row = (ev.y - (top + 204)) / 94;
            if (ev.y >= top + 204 && row >= 0 && row < kBgPerPage) {
                size_t idx = static_cast<size_t>(bg_page_ * kBgPerPage + row);
                if (idx < bg_options_.size()) {
                    cfg_.bg_image = bg_options_[idx].path;
                    cfg_.dark_mode = false;
                    cfg_.save();
                    bg_img_cache_path_.clear();
                    turns_since_full_ = cfg_.full_refresh_every;
                    dirty_ = true;
                }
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
                int x_sync  = W - 24 - 84;
                int x_dl    = x_sync - 10 - 128;
                int x_clear = x_dl - 10 - 102;
                int x_bm    = x_clear - 10 - 88;
                if (ev.x >= 180 && ev.x < x_bm - 6) {
                    // Tapping book title in top bar opens Book Detail / Synopsis!
                    open_book_detail();
                    return ReaderAction::None;
                } else if (ev.x >= x_bm - 6 && ev.x < x_clear - 6) {
                    toggle_current_bookmark();
                    panel_ = PanelMode::None;
                    dirty_ = true;
                } else if (ev.x >= x_clear - 6 && ev.x < x_dl - 6) {
                    // [清缓存]: cancel download for THIS book if active, clear cache, reload chapter
                    download_mgr_.cancel_book(book_.book_id);
                    panel_ = PanelMode::None;
                    api_.clear_book_cache(book_.book_id);
                    if (load_chapter(cur_chapter_pos_, false, 0, true)) {
                        toast_msg_ = "本书缓存已清空";
                    }
                    turns_since_full_ = cfg_.full_refresh_every;
                    dirty_ = true;
                } else if (ev.x >= x_dl - 6 && ev.x < x_sync - 6) {
                    auto dl_st = download_mgr_.status_for(book_.book_id);
                    if (dl_st.state != BookDownloadStatus::State::Idle) {
                        start_background_download(false); // toggles cancel
                    } else if (!api_.is_book_offline(book_.book_id)) {
                        start_background_download(false);
                    } else {
                        toast_msg_ = "本书已完整离线";
                        panel_ = PanelMode::None;
                        dirty_ = true;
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
                    turns_since_full_ = cfg_.full_refresh_every;
                } else if (ev.x > W - 240 && cur_chapter_pos_ + 1 < static_cast<int>(chapters_.size())) {
                    load_chapter(cur_chapter_pos_ + 1, false);
                    update_sync_position();
                    turns_since_full_ = cfg_.full_refresh_every;
                }
                return ReaderAction::None;
            }
            int col = std::clamp(ev.x * 6 / W, 0, 5);
            if (col == 0) { panel_ = PanelMode::Toc; jump_toc_to_current(); dirty_ = true; }
            else if (col == 1) { open_book_search(); }
            else if (col == 2) { panel_ = PanelMode::Brightness; dirty_ = true; }
            else if (col == 3) { panel_ = PanelMode::Typography; dirty_ = true; }
            else if (col == 4) {
                cfg_.dark_mode = !cfg_.dark_mode;
                cfg_.save();
                panel_ = PanelMode::None;
                turns_since_full_ = cfg_.full_refresh_every;
                dirty_ = true;
            }
            else if (col == 5) { panel_ = PanelMode::None; turns_since_full_ = cfg_.full_refresh_every; dirty_ = true; }
        }
        return ReaderAction::None;
    }

    // ---- 5b. In-Book Full-Text Instant Search Overlay ----
    if (panel_ == PanelMode::BookSearch) {
        const int W = display_.width();
        const int H = display_.height();
        const int kb_top = H - PinyinKeyboard::kHeight;
        const bool show_hist_bar = bs_kb_visible_ && !bs_history_.empty();
        const int hist_top = kb_top - 64;
        const int list_bottom = show_hist_bar ? hist_top : (bs_kb_visible_ ? kb_top : H - 118);
        int per_page = std::max(2, (list_bottom - 126) / 148);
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
            // Search history quick-chip bar right above keyboard (hist_top .. kb_top)
            if (show_hist_bar && ev.y >= hist_top && ev.y < kb_top) {
                if (ev.x >= W - 116) {
                    bs_history_.clear();
                    bs_history_chips_.clear();
                    save_bs_history();
                    dirty_ = true;
                    return ReaderAction::None;
                }
                for (const auto& chip : bs_history_chips_) {
                    if (ev.x >= chip.x && ev.x <= chip.x + chip.w) {
                        bs_query_ = chip.text;
                        bs_kb_.clear_composing();
                        run_book_search(true);
                        return ReaderAction::None;
                    }
                }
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
                        jump_to_search_hit(bs_hits_[idx], static_cast<int>(idx), false);
                        return ReaderAction::None;
                    }
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 5c. Write Thought Composer Overlay ----
    if (panel_ == PanelMode::WriteThought) {
        const int W = display_.width();
        const int H = display_.height();
        const int kb_top = H - PinyinKeyboard::kHeight;
        if (ev.type == EventType::MenuToggle) {
            panel_ = PanelMode::None;
            turns_since_full_ = cfg_.full_refresh_every;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            if (ev.y < 116) {
                if (ev.x < 196) {
                    panel_ = PanelMode::None;
                    turns_since_full_ = cfg_.full_refresh_every;
                    dirty_ = true;
                    return ReaderAction::None;
                }
                if (ev.x > W - 192) {
                    submit_thought();
                    return ReaderAction::None;
                }
                return ReaderAction::None;
            }
            if (ev.y >= kb_top) {
                handle_thought_keyboard_tap(ev.x, ev.y);
                return ReaderAction::None;
            }
        }
        return ReaderAction::None;
    }

    // ---- 5c. In-Text Tapped Highlight / Thought Detail Popover ----
    if (panel_ == PanelMode::NoteDetail) {
        const int W = display_.width();
        const int H = display_.height();
        if (ev.type == EventType::MenuToggle || ev.type == EventType::Quit) {
            panel_ = PanelMode::None;
            active_note_idx_ = -1;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            int cw = W - 96;
            int ch = std::min(H - 200, 740);
            int cx = (W - cw) / 2;
            int cy = (H - ch) / 2;
            // Tap outside card closes it
            if (ev.x < cx || ev.x > cx + cw || ev.y < cy || ev.y > cy + ch) {
                panel_ = PanelMode::None;
                active_note_idx_ = -1;
                dirty_ = true;
                return ReaderAction::None;
            }
            // Bottom action buttons (within last 104px of card)
            if (ev.y >= cy + ch - 104 && active_note_idx_ >= 0 &&
                active_note_idx_ < static_cast<int>(notes_.size())) {
                const auto note = notes_[static_cast<size_t>(active_note_idx_)];
                bool can_delete = !note.bookmark_id.empty();
                int cols = can_delete ? 3 : 2;
                int col = std::clamp((ev.x - cx) * cols / std::max(1, cw), 0, cols - 1);
                if (col == 0) {
                    // [写想法] / [追加想法]
                    active_note_idx_ = -1;
                    int rs = std::max(0, note.range_start);
                    open_write_thought(note.mark_text, rs, rs + std::max(1, static_cast<int>(note.mark_text.size() / 3)));
                    return ReaderAction::None;
                } else if (can_delete && col == 1) {
                    // [删除划线] or [删除想法]
                    if (note.thought.empty()) {
                        api_.remove_bookmark(note.bookmark_id);
                        toast_msg_ = "已删除划线";
                    } else {
                        api_.remove_review(note.bookmark_id);
                        toast_msg_ = "已删除想法";
                    }
                    notes_.erase(notes_.begin() + active_note_idx_);
                    api_.save_book_notes(book_.book_id, notes_);
                    active_note_idx_ = -1;
                    panel_ = PanelMode::None;
                    dirty_ = true;
                    return ReaderAction::None;
                } else {
                    // [关闭]
                    panel_ = PanelMode::None;
                    active_note_idx_ = -1;
                    dirty_ = true;
                    return ReaderAction::None;
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 5d. Half-Screen Dictionary Lookup Popup (anchored at H - 640, top half shows context!) ----
    if (panel_ == PanelMode::DictPopup) {
        const int W = display_.width();
        const int H = display_.height();
        const int top = H - 640;
        const int lines_per_page = 9;
        int max_pages = std::max(1, static_cast<int>((dict_wrapped_lines_.size() + lines_per_page - 1) / lines_per_page));

        if (ev.type == EventType::MenuToggle || ev.type == EventType::Quit) {
            panel_ = PanelMode::None;
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft) {
            if (dict_page_ + 1 < max_pages) { ++dict_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight) {
            if (dict_page_ > 0) { --dict_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Tap top half (outside popup) closes immediately
            if (ev.y < top) {
                panel_ = PanelMode::None;
                dirty_ = true;
                return ReaderAction::None;
            }
            // Top header bar of popup (top .. top + 84): right buttons [词典] [搜本书] [关闭]
            if (ev.y < top + 84) {
                if (ev.x >= W - 126) {
                    panel_ = PanelMode::None;
                    dirty_ = true;
                } else if (ev.x >= W - 260 && !dict_query_.empty()) {
                    std::string q = dict_query_;
                    panel_ = PanelMode::None;
                    open_book_search();
                    bs_query_ = q;
                    run_book_search(true);
                } else if (ev.x >= W - 372) {
                    open_dict_manager();
                }
                return ReaderAction::None;
            }
            // Dictionary switcher tabs + optional [+在线] button (top + 84 .. top + 148)
            if (ev.y < top + 148) {
                bool has_online = false;
                for (const auto& r : dict_results_) {
                    if (r.from_online) { has_online = true; break; }
                }
                if (!has_online && !dict_query_.empty() && ev.x >= W - 176) {
                    // Append online Youdao lookup alongside local dict results
                    auto all_res = dict_.lookup(dict_query_, true);
                    if (!all_res.empty()) {
                        dict_results_ = std::move(all_res);
                        // Switch directly to the newly added online tab
                        for (int i = 0; i < static_cast<int>(dict_results_.size()); ++i) {
                            if (dict_results_[static_cast<size_t>(i)].from_online) {
                                dict_tab_idx_ = i;
                                break;
                            }
                        }
                        dict_page_ = 0;
                        rebuild_dict_lines();
                        dirty_ = true;
                    }
                    return ReaderAction::None;
                }
                if (dict_results_.size() > 1) {
                    int n = static_cast<int>(std::min<size_t>(dict_results_.size(), 4));
                    int avail_w = has_online ? (W - 80) : (W - 224);
                    int tw = avail_w / std::max(1, n);
                    int idx = std::clamp((ev.x - 40) / std::max(1, tw), 0, n - 1);
                    if (idx != dict_tab_idx_) {
                        dict_tab_idx_ = idx;
                        dict_page_ = 0;
                        rebuild_dict_lines();
                        dirty_ = true;
                    }
                }
                return ReaderAction::None;
            }
            // Bottom pager bar (H - 84 .. H)
            if (ev.y >= H - 84) {
                if (ev.x < W / 3 && dict_page_ > 0) { --dict_page_; dirty_ = true; }
                else if (ev.x > (W * 2) / 3 && dict_page_ + 1 < max_pages) { ++dict_page_; dirty_ = true; }
                else if (ev.x >= W / 3 && ev.x <= (W * 2) / 3 && dict_results_.empty()) {
                    // Retry online lookup
                    open_dict_lookup(dict_query_);
                }
                return ReaderAction::None;
            }
            // Tap body left/right turns definition page when multi-page
            if (max_pages > 1) {
                if (ev.x < W / 2 && dict_page_ > 0) { --dict_page_; dirty_ = true; }
                else if (ev.x >= W / 2 && dict_page_ + 1 < max_pages) { ++dict_page_; dirty_ = true; }
            }
        }
        return ReaderAction::None;
    }

    // ---- 5e. Full-Screen Offline Dictionary Manager (2 Tabs: Installed Sort/Delete + Free Download) ----
    if (panel_ == PanelMode::DictManager) {
        const int W = display_.width();
        const int H = display_.height();
        const int per_page = std::max(1, (H - 232 - 144) / 116);
        const int max_pages = std::max(1, static_cast<int>((dict_local_items_.size() + per_page - 1) / per_page));

        auto close_mgr = [&]() {
            if (!dict_query_.empty()) {
                open_dict_lookup(dict_query_);
            } else {
                panel_ = PanelMode::None;
                dirty_ = true;
            }
        };
        if (ev.type == EventType::MenuToggle || ev.type == EventType::Quit) {
            close_mgr();
            return ReaderAction::None;
        }
        if (dict_mgr_tab_ == 0 && (ev.type == EventType::NextPage || ev.type == EventType::SwipeLeft)) {
            if (dict_mgr_page_ + 1 < max_pages) { ++dict_mgr_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (dict_mgr_tab_ == 0 && (ev.type == EventType::PrevPage || ev.type == EventType::SwipeRight)) {
            if (dict_mgr_page_ > 0) { --dict_mgr_page_; dirty_ = true; }
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap) {
            // Top bar (0..114): [Wi-Fi 传词典] | [返回]
            if (ev.y < 114) {
                if (ev.x >= W - 160) {
                    close_mgr();
                } else if (ev.x >= W - 380) {
                    open_dict_wifi_upload();
                }
                return ReaderAction::None;
            }
            // 2-Tab bar (114..176): [已安装词典] | [免费词典下载]
            if (ev.y >= 114 && ev.y < 176) {
                int next_tab = (ev.x < W / 2) ? 0 : 1;
                if (next_tab != dict_mgr_tab_) {
                    dict_mgr_tab_ = next_tab;
                    dict_mgr_page_ = 0;
                    dict_local_items_ = dict_.list_local_dicts();
                    dict_catalog_ = dict_.list_catalog();
                    dirty_ = true;
                }
                return ReaderAction::None;
            }

            if (dict_mgr_tab_ == 0) {
                // Bottom pager when multiple pages
                if (max_pages > 1 && ev.y >= H - 144 && ev.y < H - 84) {
                    if (ev.x < W / 3 && dict_mgr_page_ > 0) { --dict_mgr_page_; dirty_ = true; }
                    else if (ev.x > (W * 2) / 3 && dict_mgr_page_ + 1 < max_pages) { ++dict_mgr_page_; dirty_ = true; }
                    return ReaderAction::None;
                }
                // Installed local dict rows (y = 232 + row * 116, card h = 104)
                const int start = dict_mgr_page_ * per_page;
                const int end = std::min(static_cast<int>(dict_local_items_.size()), start + per_page);
                const int del_x = W - 48 - 104 - 16;
                const int dn_x  = del_x - 10 - 68;
                const int up_x  = dn_x - 10 - 68;
                for (int idx = start; idx < end; ++idx) {
                    int row = idx - start;
                    int ry = 232 + row * 116;
                    if (ev.y >= ry && ev.y < ry + 104) {
                        const auto item = dict_local_items_[static_cast<size_t>(idx)];
                        if (ev.x >= up_x - 4 && ev.x < up_x + 72) {
                            if (idx > 0 && dict_.move_local_dict(item.id, -1)) {
                                dict_local_items_ = dict_.list_local_dicts();
                                if (idx - 1 < dict_mgr_page_ * per_page && dict_mgr_page_ > 0) --dict_mgr_page_;
                                toast_msg_ = "已上移：" + item.name;
                                dirty_ = true;
                            }
                        } else if (ev.x >= dn_x - 4 && ev.x < dn_x + 72) {
                            if (idx + 1 < static_cast<int>(dict_local_items_.size()) && dict_.move_local_dict(item.id, +1)) {
                                dict_local_items_ = dict_.list_local_dicts();
                                if (idx + 1 >= (dict_mgr_page_ + 1) * per_page) ++dict_mgr_page_;
                                toast_msg_ = "已下移：" + item.name;
                                dirty_ = true;
                            }
                        } else if (ev.x >= del_x - 4 && ev.x <= W - 48) {
                            if (item.deletable) {
                                if (dict_.remove_local_dict(item.id)) {
                                    dict_local_items_ = dict_.list_local_dicts();
                                    dict_catalog_ = dict_.list_catalog();
                                    int new_max = std::max(1, static_cast<int>((dict_local_items_.size() + per_page - 1) / per_page));
                                    if (dict_mgr_page_ >= new_max) dict_mgr_page_ = new_max - 1;
                                    toast_msg_ = "已删除词典：" + item.name;
                                    dirty_ = true;
                                }
                            } else {
                                toast_msg_ = "KOReader 共享词典受保护，请在 KOReader 中管理";
                                dirty_ = true;
                            }
                        }
                        return ReaderAction::None;
                    }
                }
            } else {
                // Tab 1: Built-in free open-source catalog rows (y = 204 + i * 144, h = 132)
                auto dp = dict_.download_progress();
                for (int i = 0; i < static_cast<int>(dict_catalog_.size()); ++i) {
                    int ry = 204 + i * 144;
                    if (ev.y >= ry && ev.y < ry + 132) {
                        if (ev.x >= W - 224) {
                            const auto& it = dict_catalog_[static_cast<size_t>(i)];
                            if (dp.active && dp.dict_id == it.id) {
                                dict_.cancel_background_download();
                                toast_msg_ = "正在取消下载...";
                                dirty_ = true;
                            } else if (it.installed) {
                                dict_.remove_catalog_dict(it.dir_name);
                                dict_catalog_ = dict_.list_catalog();
                                dict_local_items_ = dict_.list_local_dicts();
                                toast_msg_ = "已删除词典";
                                dirty_ = true;
                            } else if (dp.active) {
                                toast_msg_ = "已有词典正在后台下载，请稍候";
                                dirty_ = true;
                            } else {
                                if (dict_.start_background_download(it)) {
                                    toast_msg_ = "已开始后台下载，可返回继续看书";
                                }
                                dirty_ = true;
                            }
                        }
                        return ReaderAction::None;
                    }
                }
            }
        }
        return ReaderAction::None;
    }

    // ---- 5f. Wi-Fi Dictionary Upload Overlay ----
    if (panel_ == PanelMode::DictWifiUpload) {
        const int W = display_.width();
        if (ev.type == EventType::MenuToggle || ev.type == EventType::Quit) {
            close_dict_wifi_upload();
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap && ev.y < 114 && ev.x >= W - 240) {
            close_dict_wifi_upload();
            return ReaderAction::None;
        }
        return ReaderAction::None;
    }

    // ---- 6. Normal Reading Mode (with Native-Grade Long-Press & Drag-Handle Highlighting!) ----
    if (sel_active_) {
        // Grabbing either start or end handle while selection menu is open immediately enters live drag!
        if ((ev.type == EventType::DragStart || ev.type == EventType::LongPress) &&
            sel_menu_open_ && !page_chars_.empty() && sel_anchor_ >= 0 && sel_end_ >= 0) {
            int n_chars = static_cast<int>(page_chars_.size());
            int lo = std::clamp(std::min(sel_anchor_, sel_end_), 0, n_chars - 1);
            int hi = std::clamp(std::max(sel_anchor_, sel_end_), 0, n_chars - 1);
            const auto& b0 = page_chars_[static_cast<size_t>(lo)];
            const auto& b1 = page_chars_[static_cast<size_t>(hi)];

            // Start handle center: (b0.x0, b0.y_top - 16); End handle center: (b1.x1, b1.y_base + 20)
            int d_start = std::abs(ev.x - b0.x0) + std::abs(ev.y - (b0.y_top - 16));
            int d_end   = std::abs(ev.x - b1.x1) + std::abs(ev.y - (b1.y_base + 20));
            constexpr int kHandleGrabRadius = 110; // Generous Manhattan radius for fingers on E-Ink

            if (std::min(d_start, d_end) <= kHandleGrabRadius) {
                if (d_start <= d_end) {
                    // Dragging start handle: keep hi fixed as anchor, move lo!
                    sel_anchor_ = hi;
                    sel_end_ = lo;
                } else {
                    // Dragging end handle: keep lo fixed as anchor, move hi!
                    sel_anchor_ = lo;
                    sel_end_ = hi;
                }
                sel_prev_end_ = sel_end_;
                sel_dragging_ = true;
                sel_has_moved_ = true;
                sel_menu_open_ = false;
                input_.set_direct_drag_mode(false);
                // Full redraw once to hide the popup menu cleanly, then fast DU drag updates follow
                dirty_ = true;
                return ReaderAction::None;
            }
            // Dragged elsewhere on text -> start a brand-new selection smoothly
            int idx = hit_test_char(ev.x, ev.y);
            if (idx >= 0) {
                sel_anchor_ = idx;
                sel_end_ = idx;
                sel_prev_end_ = idx;
                sel_dragging_ = true;
                sel_has_moved_ = true;
                sel_menu_open_ = false;
                input_.set_direct_drag_mode(false);
                dirty_ = true;
                return ReaderAction::None;
            }
        }
        if (ev.type == EventType::DragMove && sel_dragging_) {
            if (!sel_has_moved_) {
                if (std::abs(ev.x - sel_press_x_) > 24 || std::abs(ev.y - sel_press_y_) > 24) {
                    sel_has_moved_ = true;
                } else {
                    return ReaderAction::None;
                }
            }
            int idx = hit_test_char(ev.x, ev.y);
            if (idx >= 0 && idx != sel_end_) {
                sel_prev_end_ = sel_end_;
                sel_end_ = idx;
                sel_fast_drag_dirty_ = true;
            }
            return ReaderAction::None;
        }
        if (ev.type == EventType::DragEnd && sel_dragging_) {
            if (sel_has_moved_) {
                int idx = hit_test_char(ev.x, ev.y);
                if (idx >= 0) sel_end_ = idx;
            }
            sel_dragging_ = false;
            sel_has_moved_ = false;
            sel_menu_open_ = true;
            sel_fast_drag_dirty_ = false;
            input_.set_direct_drag_mode(true);
            dirty_ = true;
            return ReaderAction::None;
        }
        if (ev.type == EventType::Tap && sel_menu_open_) {
            Rect mr = selection_menu_rect();
            if (ev.x >= mr.x && ev.x <= mr.x + mr.w && ev.y >= mr.y && ev.y <= mr.y + mr.h) {
                int col = std::clamp((ev.x - mr.x) * 4 / std::max(1, mr.w), 0, 3);
                // Top fine-tune strip (mr.y .. mr.y + 62): [ 起点 ◀ ] [ 起点 ▶ ] [ 终点 ◀ ] [ 终点 ▶ ]
                if (ev.y < mr.y + 62 && !page_chars_.empty() && sel_anchor_ >= 0 && sel_end_ >= 0) {
                    int n_chars = static_cast<int>(page_chars_.size());
                    int lo = std::clamp(std::min(sel_anchor_, sel_end_), 0, n_chars - 1);
                    int hi = std::clamp(std::max(sel_anchor_, sel_end_), 0, n_chars - 1);
                    if (col == 0 && lo > 0) --lo;
                    else if (col == 1 && lo < hi) ++lo;
                    else if (col == 2 && hi > lo) --hi;
                    else if (col == 3 && hi + 1 < n_chars) ++hi;
                    sel_anchor_ = lo;
                    sel_end_ = hi;
                    dirty_ = true;
                    return ReaderAction::None;
                }
                int overlap_idx = find_overlapping_note_idx();
                int sb = 0, eb = 0;
                std::string sel_txt = selected_plain_text(sb, eb);
                auto count_utf8_chars = [](const std::string& s, size_t max_bytes) -> int {
                    int n = 0;
                    size_t lim = std::min(s.size(), max_bytes);
                    for (size_t i = 0; i < lim; ++i) {
                        unsigned char c = static_cast<unsigned char>(s[i]);
                        if (c == '\x01' || c == '\x02') continue;
                        if ((c & 0xC0) != 0x80) ++n;
                    }
                    return n;
                };
                int ch_start = 0;
                for (int pi = 0; pi < cur_page_ && pi < static_cast<int>(pages_.size()); ++pi) {
                    for (const auto& ln : pages_[static_cast<size_t>(pi)].lines) {
                        ch_start += count_utf8_chars(ln.text, ln.text.size());
                    }
                }
                ch_start += count_utf8_chars(page_plain_text_, static_cast<size_t>(sb));
                int ch_end = ch_start + std::max(1, count_utf8_chars(sel_txt, sel_txt.size()));

                if (col == 0) {
                    if (overlap_idx >= 0 && overlap_idx < static_cast<int>(notes_.size())) {
                        // [删除划线]
                        std::string bid = notes_[static_cast<size_t>(overlap_idx)].bookmark_id;
                        if (!bid.empty()) api_.remove_bookmark(bid);
                        notes_.erase(notes_.begin() + overlap_idx);
                        api_.save_book_notes(book_.book_id, notes_);
                        toast_msg_ = "已删除划线";
                    } else if (!sel_txt.empty() && cur_chapter_pos_ >= 0 &&
                               cur_chapter_pos_ < static_cast<int>(chapters_.size())) {
                        // [划线]
                        const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
                        std::string new_bid, err;
                        bool synced = api_.add_bookmark(book_.book_id, ch.chapter_uid, ch.chapter_idx, book_.version,
                                                        ch_start, ch_end, sel_txt, new_bid, &err);
                        BookNoteItem ni;
                        ni.bookmark_id = new_bid;
                        ni.chapter_uid = ch.chapter_uid;
                        ni.chapter_title = ch.title;
                        ni.mark_text = sel_txt;
                        ni.range_start = ch_start;
                        ni.create_time = now;
                        notes_.push_back(std::move(ni));
                        sort_book_notes();
                        api_.save_book_notes(book_.book_id, notes_);
                        toast_msg_ = synced ? "已划线并同步" : "已本地保存划线";
                    }
                    sel_active_ = false;
                    sel_menu_open_ = false;
                    input_.set_direct_drag_mode(false);
                    dirty_ = true;
                    return ReaderAction::None;
                } else if (col == 1 && !sel_txt.empty()) {
                    // [写想法]
                    sel_active_ = false;
                    sel_menu_open_ = false;
                    input_.set_direct_drag_mode(false);
                    open_write_thought(sel_txt, ch_start, ch_end);
                    return ReaderAction::None;
                } else if (col == 2 && !sel_txt.empty()) {
                    // [查词]: local StarDict (0 RAM binary search) + online fallback!
                    sel_active_ = false;
                    sel_menu_open_ = false;
                    input_.set_direct_drag_mode(false);
                    open_dict_lookup(sel_txt);
                    return ReaderAction::None;
                } else if (col == 3 && !sel_txt.empty()) {
                    // [搜本书]: instant search selected word/phrase across the whole book!
                    sel_active_ = false;
                    sel_menu_open_ = false;
                    input_.set_direct_drag_mode(false);
                    open_book_search();
                    bs_query_ = sel_txt;
                    run_book_search(true);
                    return ReaderAction::None;
                }
            }
            // Tap anywhere outside selection menu -> cancel selection
            sel_active_ = false;
            sel_dragging_ = false;
            sel_menu_open_ = false;
            input_.set_direct_drag_mode(false);
            dirty_ = true;
            return ReaderAction::None;
        }
        // Any other key/swipe cancels selection cleanly
        if (ev.type != EventType::None) {
            sel_active_ = false;
            sel_dragging_ = false;
            sel_menu_open_ = false;
            input_.set_direct_drag_mode(false);
            dirty_ = true;
        }
        return ReaderAction::None;
    }

    if (ev.type == EventType::LongPress) {
        build_page_char_boxes();
        int idx = hit_test_char(ev.x, ev.y);
        if (idx >= 0) {
            sel_active_ = true;
            sel_dragging_ = true;
            sel_has_moved_ = false;
            sel_press_x_ = ev.x;
            sel_press_y_ = ev.y;
            sel_menu_open_ = false;
            sel_anchor_ = idx;
            // Smart word selection: if user long-presses an English letter, auto-select the whole word!
            auto is_word_ascii = [&](int ci) -> bool {
                if (ci < 0 || ci >= static_cast<int>(page_chars_.size())) return false;
                const auto& b = page_chars_[static_cast<size_t>(ci)];
                if (b.byte_len != 1 || b.byte_pos >= page_plain_text_.size()) return false;
                unsigned char ch = static_cast<unsigned char>(page_plain_text_[b.byte_pos]);
                return std::isalnum(ch) || ch == '\'' || ch == '-';
            };
            if (is_word_ascii(idx)) {
                int lo = idx, hi = idx;
                while (lo > 0 && is_word_ascii(lo - 1) && (idx - lo) < 24) --lo;
                while (hi + 1 < static_cast<int>(page_chars_.size()) && is_word_ascii(hi + 1) && (hi - idx) < 24) ++hi;
                sel_anchor_ = lo;
                sel_end_ = hi;
            } else {
                // Single CJK character on stationary long-press (easy single-char dict lookup;
                // dragging immediately extends the selection across multiple characters/lines).
                sel_end_ = idx;
            }
            sel_prev_end_ = sel_end_;
            sel_fast_drag_dirty_ = true;
        }
        return ReaderAction::None;
    }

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
        // Search hit shuttle bar: [ ‹ 上一处 | 列表 3/12 | 下一处 › | 返回 ]
        if (bs_active_hit_idx_ >= 0 && !bs_hits_.empty() && ev.y >= H - 84 &&
            ev.x >= W / 2 - 280 && ev.x <= W / 2 + 280) {
            int rel_x = ev.x - (W / 2 - 280);
            int part = std::clamp(rel_x * 4 / 560, 0, 3);
            if (part == 0) {
                if (bs_active_hit_idx_ > 0) {
                    jump_to_search_hit(bs_hits_[static_cast<size_t>(bs_active_hit_idx_ - 1)], bs_active_hit_idx_ - 1, true);
                } else {
                    toast_msg_ = "已是第 1 处结果";
                    dirty_ = true;
                }
            } else if (part == 1) {
                panel_ = PanelMode::BookSearch;
                bs_kb_visible_ = false;
                dirty_ = true;
            } else if (part == 2) {
                if (bs_active_hit_idx_ + 1 < static_cast<int>(bs_hits_.size())) {
                    jump_to_search_hit(bs_hits_[static_cast<size_t>(bs_active_hit_idx_ + 1)], bs_active_hit_idx_ + 1, true);
                } else {
                    toast_msg_ = "已是最后一处结果";
                    dirty_ = true;
                }
            } else {
                // Return to original reading position and dismiss shuttle
                bs_active_hit_idx_ = -1;
                bs_highlight_query_.clear();
                if (has_jump_back_) {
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
                }
                dirty_ = true;
            }
            return ReaderAction::None;
        }
        // 1-tap [‹ 返回原处] pill on footer bar after jumping via TOC or bookmark
        if (has_jump_back_ && ev.y >= H - 82 && ev.x >= W / 2 - 140 && ev.x <= W / 2 + 140) {
            int dst_ch = jump_back_chapter_;
            int dst_pg = jump_back_page_;
            has_jump_back_ = false;
            bs_active_hit_idx_ = -1;
            bs_highlight_query_.clear();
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
                if (img.is_inline) continue; // Don't open full-screen lightbox on tiny inline character glyphs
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
                    viewer_zoom_pct_ = 100;
                    viewer_scroll_x_ = 0;
                    viewer_scroll_y_ = 0;
                    viewer_center_pan_ = false;
                    viewer_img_total_w_ = 0;
                    viewer_img_total_h_ = 0;
                    viewer_cache_key_.clear();
                    panel_ = PanelMode::ImageViewer;
                    dirty_ = true;
                    return ReaderAction::None;
                }
            }
        }
        // Check if user tapped directly on a saved highlight / thought underline
        if (!page_note_boxes_.empty()) {
            int hit_note = -1;
            for (const auto& nb : page_note_boxes_) {
                if (ev.x >= nb.x0 - 6 && ev.x <= nb.x1 + 6 &&
                    ev.y >= nb.y0 - 4 && ev.y <= nb.y1 + 8) {
                    if (nb.note_idx >= 0 && nb.note_idx < static_cast<int>(notes_.size())) {
                        // Prefer a note that has a thought attached if multiple overlap
                        if (hit_note < 0 || !notes_[static_cast<size_t>(nb.note_idx)].thought.empty()) {
                            hit_note = nb.note_idx;
                        }
                    }
                }
            }
            if (hit_note >= 0) {
                active_note_idx_ = hit_note;
                panel_ = PanelMode::NoteDetail;
                dirty_ = true;
                return ReaderAction::None;
            }
        }
        // Kindle-native top-right corner quick-tap toggles bookmark on current page!
        if (ev.x >= display_.width() - 150 && ev.y <= 120) {
            toggle_current_bookmark();
            dirty_ = true;
            return ReaderAction::None;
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

namespace {
void invert_canvas_rect(Canvas& canvas, int rx, int ry, int rw, int rh) {
    const int W = canvas.width();
    const int H = canvas.height();
    int x0 = std::clamp(rx, 0, W);
    int y0 = std::clamp(ry, 0, H);
    int x1 = std::clamp(rx + rw, 0, W);
    int y1 = std::clamp(ry + rh, 0, H);
    uint8_t* data = canvas.data();
    for (int y = y0; y < y1; ++y) {
        uint8_t* row = data + static_cast<size_t>(y) * W;
        for (int x = x0; x < x1; ++x) {
            row[x] = static_cast<uint8_t>(255 - row[x]);
        }
    }
}
void invert_canvas(Canvas& canvas) {
    invert_canvas_rect(canvas, 0, 0, canvas.width(), canvas.height());
}
} // namespace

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
        fill_reading_bg_rect(canvas, footer_rect.x, footer_rect.y, footer_rect.w, footer_rect.h);

        std::string status_part;
        auto st_cur = download_mgr_.status_for(book_.book_id);
        auto sum = download_mgr_.active_summary();
        auto dp = dict_.download_progress();
        if (st_cur.state == BookDownloadStatus::State::Downloading) {
            status_part = "后台下载 " + std::to_string(st_cur.done) + "/" + std::to_string(st_cur.total);
        } else if (st_cur.state == BookDownloadStatus::State::Queued) {
            status_part = "排队离线中";
        } else if (dp.active) {
            status_part = dp.extracting ? "词典解压中..." : ("词典下载 " + std::to_string(dp.pct) + "%");
        } else if (!toast_msg_.empty()) {
            status_part = toast_msg_;
        } else if (sum.active) {
            status_part = "后台下载 " + std::to_string(sum.done) + "/" + std::to_string(sum.total);
        } else {
            status_part = sync_.last_sync_status();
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

        if (cfg_.dark_mode) {
            invert_canvas_rect(canvas, footer_rect.x, footer_rect.y, footer_rect.w, footer_rect.h);
        }
        display_.present(canvas.data(), RefreshMode::QualityPartial, &footer_rect);
        return;
    }

    // Ultra-fast DU / A2 sub-rectangle refresh while dragging text selection (~80ms, zero full-screen flash!)
    if (sel_fast_drag_dirty_ && sel_active_ && !pages_.empty() && panel_ == PanelMode::None) {
        sel_fast_drag_dirty_ = false;
        build_page_char_boxes();
        if (!page_chars_.empty() && sel_anchor_ >= 0 && sel_end_ >= 0) {
            int lo = std::clamp(std::min({sel_anchor_, sel_end_, sel_prev_end_ >= 0 ? sel_prev_end_ : sel_end_}),
                                0, static_cast<int>(page_chars_.size()) - 1);
            int hi = std::clamp(std::max({sel_anchor_, sel_end_, sel_prev_end_ >= 0 ? sel_prev_end_ : sel_end_}),
                                0, static_cast<int>(page_chars_.size()) - 1);
            int y_min = std::max(64, page_chars_[static_cast<size_t>(lo)].y_top - 34);
            int y_max = std::min(canvas.height() - 60, page_chars_[static_cast<size_t>(hi)].y_base + 38);
            Rect dirty_r{std::max(0, cfg_.margin_x - 20), y_min,
                         std::max(1, canvas.width() - std::max(0, cfg_.margin_x - 20) * 2),
                         std::max(1, y_max - y_min)};
            // Repaint ONLY the affected lines cleanly into canvas and push via FastPartial (DU/A2)
            fill_reading_bg_rect(canvas, dirty_r.x, dirty_r.y, dirty_r.w, dirty_r.h);
            draw_page_highlights_and_selection(canvas, true);
            const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
            for (const auto& line : pg.lines) {
                if (line.y_baseline + 16 < dirty_r.y || line.y_baseline - line.font_size - 8 > dirty_r.y + dirty_r.h) {
                    continue;
                }
                font_.draw_text(canvas, line.x_offset, line.y_baseline, line.text, line.font_size, 0, line.is_heading);
            }
            invert_active_selection(canvas);
            draw_selection_handles(canvas);
            if (cfg_.dark_mode) {
                invert_canvas_rect(canvas, dirty_r.x, dirty_r.y, dirty_r.w, dirty_r.h);
            }
            display_.present(canvas.data(), RefreshMode::FastPartial, &dirty_r);
        }
        return;
    }

    // Ultra-fast DU partial-rect refresh during in-book search & thought typing (< 80ms!)
    if (!force_full_refresh && dirty_ && panel_ == PanelMode::BookSearch && bs_fast_kb_dirty_ && bs_kb_visible_) {
        dirty_ = false;
        bs_fast_kb_dirty_ = false;
        const int W = canvas.width();
        const int H = canvas.height();
        int btn_w = 146;
        int btn_x = W - 40 - btn_w;
        int box_w = btn_x - 200 - 18;
        Rect input_r{200, 22, box_w, 72};
        canvas.fill_rect(input_r.x, input_r.y, input_r.w, input_r.h, 255);
        canvas.stroke_rect(input_r.x, input_r.y, input_r.w, input_r.h, 2, 0);
        std::string display_q = bs_query_;
        if (bs_kb_.has_composing()) {
            const std::string& py = bs_kb_.segmented_pinyin().empty() ? bs_kb_.raw_pinyin() : bs_kb_.segmented_pinyin();
            display_q += (display_q.empty() ? "" : " ") + py;
        }
        if (display_q.empty()) {
            font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "在《" + book_.title + "》中搜索...", 28, 95);
        } else {
            font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
        }
        if (cfg_.dark_mode) invert_canvas_rect(canvas, input_r.x, input_r.y, input_r.w, input_r.h);
        display_.present(canvas.data(), RefreshMode::FastPartial, &input_r);

        Rect strip_r{0, H - PinyinKeyboard::kHeight, W, PinyinKeyboard::kTopStripHeight};
        bs_kb_.render_top_strip(canvas);
        if (cfg_.dark_mode) invert_canvas_rect(canvas, strip_r.x, strip_r.y, strip_r.w, strip_r.h);
        display_.present(canvas.data(), RefreshMode::FastPartial, &strip_r);
        return;
    }

    if (!force_full_refresh && dirty_ && panel_ == PanelMode::WriteThought && th_fast_kb_dirty_) {
        dirty_ = false;
        th_fast_kb_dirty_ = false;
        const int W = canvas.width();
        const int H = canvas.height();
        const int kb_top = H - PinyinKeyboard::kHeight;
        int box_y = 140 + 136 + 28;
        int box_h = std::max(140, kb_top - box_y - 24);
        Rect box_r{48, box_y, W - 96, box_h};
        canvas.fill_rect(box_r.x, box_r.y, box_r.w, box_r.h, 255);
        canvas.stroke_rect(box_r.x, box_r.y, box_r.w, box_r.h, 2, 40);
        std::string body = th_text_;
        if (th_kb_.has_composing()) {
            const std::string& py = th_kb_.segmented_pinyin().empty() ? th_kb_.raw_pinyin() : th_kb_.segmented_pinyin();
            body += (body.empty() ? "" : " ") + py;
        }
        if (body.empty()) {
            font_.draw_text(canvas, 68, box_y + 54, "写下你的想法...", 34, 110);
        } else {
            std::string show = body + "|";
            int tmax = W - 136;
            size_t pos = 0;
            int ty = box_y + 52;
            while (pos < show.size() && ty < box_y + box_h - 16) {
                size_t ls = pos;
                int cw = 0;
                while (pos < show.size()) {
                    size_t prev = pos;
                    uint32_t cp = utf8_next(show, pos);
                    if (cp == 0) break;
                    int adv = font_.get_glyph(cp, 34).advance_x;
                    if (cw + adv > tmax && prev > ls) { pos = prev; break; }
                    cw += adv;
                }
                font_.draw_text(canvas, 68, ty, show.substr(ls, pos - ls), 34, 0);
                ty += 50;
            }
        }
        if (cfg_.dark_mode) invert_canvas_rect(canvas, box_r.x, box_r.y, box_r.w, box_r.h);
        display_.present(canvas.data(), RefreshMode::FastPartial, &box_r);

        Rect strip_r{0, kb_top, W, PinyinKeyboard::kTopStripHeight};
        th_kb_.render_top_strip(canvas);
        if (cfg_.dark_mode) invert_canvas_rect(canvas, strip_r.x, strip_r.y, strip_r.w, strip_r.h);
        display_.present(canvas.data(), RefreshMode::FastPartial, &strip_r);
        return;
    }

    if (!dirty_ && !force_full_refresh) return;
    dirty_ = false;
    footer_dirty_ = false;
    bs_fast_kb_dirty_ = false;
    th_fast_kb_dirty_ = false;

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
        if (cfg_.dark_mode) invert_canvas(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::BookSearch) {
        render_book_search(canvas);
        if (cfg_.dark_mode) invert_canvas(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::WriteThought) {
        render_write_thought(canvas);
        if (cfg_.dark_mode) invert_canvas(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::BookDetail) {
        render_book_detail(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::DictManager) {
        render_dict_manager(canvas);
        if (cfg_.dark_mode) invert_canvas(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    if (panel_ == PanelMode::DictWifiUpload) {
        render_dict_wifi_upload(canvas);
        if (cfg_.dark_mode) invert_canvas(canvas);
        display_.present(canvas.data(), RefreshMode::QualityPartial);
        return;
    }

    // Apply reading background (solid shade or bundled/custom E-Ink background texture image)
    fill_reading_bg(canvas);

    // Crisp high-contrast header + Kindle-style bookmark ribbon in top-right corner when bookmarked
    std::string ch_title = (cur_chapter_pos_ < static_cast<int>(chapters_.size()))
        ? chapters_[static_cast<size_t>(cur_chapter_pos_)].title : "";
    font_.draw_text_clipped(canvas, cfg_.margin_x, 50, W - cfg_.margin_x * 2 - 260, ch_title, 24, 55);
    font_.draw_text_clipped(canvas, W - cfg_.margin_x - 240, 50, 240, book_.title, 24, 65);
    if (find_current_page_bookmark_idx() >= 0) {
        const int rx = W - 40, rw = 24, rh = 44;
        for (int y = 0; y < rh; ++y) {
            for (int x = 0; x < rw; ++x) {
                // Classic V-notch at bottom of ribbon
                int dx = std::abs(x - rw / 2);
                if (y > rh - 13 && (rh - 1 - y) > dx) continue;
                canvas.set_pixel(rx + x, y, 0);
            }
        }
    }

    bool has_images = false;
    struct DrawnImg { int x; int y; GrayImage gi; };
    std::vector<DrawnImg> dark_preserve_imgs;
    if (!error_msg_.empty()) {
        font_.draw_text_clipped(canvas, cfg_.margin_x, 220, W - cfg_.margin_x * 2, error_msg_, 30, 30);
    } else if (!pages_.empty()) {
        // Probe exact ground-truth pixel dimensions for any block image on this page not yet probed
        // (eliminates giant vertical gaps from missing or mismatched HTML data-ratio attributes).
        {
            bool need_repaginate = false;
            const auto& cur_imgs = pages_[static_cast<size_t>(cur_page_)].images;
            for (const auto& img : cur_imgs) {
                if (img.is_inline || img.url.empty() || img.url == "__book_cover__") continue;
                for (auto& blk : cur_blocks_) {
                    if (blk.kind == ContentBlock::Kind::Image && blk.image_url == img.url && !blk.dims_probed) {
                        std::string p;
                        int iw = 0, ih = 0;
                        if (api_.fetch_image(book_.book_id, img.url, p) && probe_image_size(p, iw, ih) &&
                            iw > 0 && ih > 0) {
                            bool changed = (blk.orig_w <= 0 || blk.orig_h <= 0 ||
                                            std::abs(blk.orig_w - iw) * 10 > iw ||
                                            std::abs(blk.orig_h - ih) * 10 > ih);
                            blk.orig_w = iw;
                            blk.orig_h = ih;
                            blk.dims_probed = true;
                            if (changed) need_repaginate = true;
                        }
                    }
                }
            }
            if (need_repaginate) {
                repaginate_current();
            }
        }
        const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
        for (const auto& img : pg.images) {
            std::string img_path;
            GrayImage gi;
            bool got_img = (img.url == "__book_cover__")
                ? (api_.fetch_cover(book_.book_id, book_.cover_url, img_path, true) ||
                   !(img_path = api_.cached_cover_path(book_.book_id, true)).empty())
                : api_.fetch_image(book_.book_id, img.url, img_path);
            if (got_img && load_eink_image(img_path, img.max_w, img.max_h, gi)) {
                int draw_x = img.x + (img.max_w - gi.width) / 2;
                int draw_y = img.y + (img.max_h - gi.height) / 2;
                if (cfg_.dark_mode && !img.is_inline) {
                    dark_preserve_imgs.push_back({draw_x, draw_y, std::move(gi)});
                } else {
                    canvas.blit_gray(draw_x, draw_y, gi.width, gi.height, gi.pixels.data());
                }
                if (!img.is_inline) has_images = true;
            } else if (img.is_inline) {
                canvas.stroke_rect(img.x + 2, img.y + 2, std::max(8, img.max_w - 4), std::max(8, img.max_h - 4), 1, 140);
            } else {
                canvas.stroke_rect(img.x + 80, img.y + 10, img.max_w - 160, std::min(img.max_h - 20, 120), 1, 160);
                std::string ph = "[插图未加载]";
                int pw = font_.measure_width(ph, 22);
                font_.draw_text(canvas, img.x + (img.max_w - pw) / 2, img.y + 72, ph, 22, 130);
            }
        }
        build_page_char_boxes();
        draw_page_highlights_and_selection(canvas, false);
        for (const auto& line : pg.lines) {
            font_.draw_text(canvas, line.x_offset, line.y_baseline, line.text, line.font_size, 0, line.is_heading);
        }
        if (sel_active_) {
            invert_active_selection(canvas);
            draw_selection_handles(canvas);
        }
        if (sel_active_ && sel_menu_open_) {
            draw_selection_menu(canvas);
        }
    }

    // Subtle footer (shows background download progress cleanly without any popup)
    std::string status_part;
    auto st_cur = download_mgr_.status_for(book_.book_id);
    auto sum = download_mgr_.active_summary();
    auto dp_foot = dict_.download_progress();
    if (st_cur.state == BookDownloadStatus::State::Downloading) {
        status_part = "后台下载 " + std::to_string(st_cur.done) + "/" + std::to_string(st_cur.total);
    } else if (st_cur.state == BookDownloadStatus::State::Queued) {
        status_part = "排队离线中";
    } else if (dp_foot.active) {
        status_part = dp_foot.extracting ? "词典解压中..." : ("词典下载 " + std::to_string(dp_foot.pct) + "%");
    } else if (!toast_msg_.empty()) {
        status_part = toast_msg_;
    } else if (sum.active) {
        status_part = "后台下载 " + std::to_string(sum.done) + "/" + std::to_string(sum.total);
    } else {
        status_part = sync_.last_sync_status();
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

    // Unobtrusive footer center pill: search shuttle bar OR 1-tap [‹ 返回原处]
    if (bs_active_hit_idx_ >= 0 && !bs_hits_.empty() && panel_ == PanelMode::None) {
        const int pw = 560, ph = 44;
        int px = (W - pw) / 2;
        int py = H - 56;
        canvas.fill_rect(px, py, pw, ph, 246);
        canvas.stroke_rect(px, py, pw, ph, 2, 0);
        int cw = pw / 4;
        std::string mid = std::to_string(bs_active_hit_idx_ + 1) + "/" + std::to_string(bs_hits_.size());
        std::string lbls[4] = {"‹ 上一处", "列表 " + mid, "下一处 ›", "返回原处"};
        for (int i = 0; i < 4; ++i) {
            if (i > 0) canvas.draw_vline(px + i * cw, py + 8, ph - 16, 160);
            bool disabled = (i == 0 && bs_active_hit_idx_ == 0) ||
                            (i == 2 && bs_active_hit_idx_ + 1 >= static_cast<int>(bs_hits_.size()));
            int lw = font_.measure_width(lbls[i], 22);
            font_.draw_text(canvas, px + i * cw + std::max(4, (cw - lw) / 2), py + 30, lbls[i], 22, disabled ? 150 : 0);
        }
    } else if (has_jump_back_ && panel_ == PanelMode::None) {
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
    } else if (panel_ == PanelMode::BgPicker) {
        render_bg_panel(canvas);
    } else if (panel_ == PanelMode::Brightness) {
        render_brightness_panel(canvas);
    } else if (panel_ == PanelMode::NoteDetail) {
        render_note_detail_panel(canvas);
    } else if (panel_ == PanelMode::DictPopup) {
        render_dict_popup(canvas);
    }

    bool custom_bg = !cfg_.dark_mode && (!cfg_.bg_image.empty() || cfg_.bg_gray < 255);
    bool img_transition = (panel_ == PanelMode::None) && (has_images || prev_page_had_images_ || custom_bg);
    bool do_full = force_full_refresh || img_transition || (turns_since_full_ >= cfg_.full_refresh_every);
    if (do_full) turns_since_full_ = 0;
    if (panel_ == PanelMode::None) prev_page_had_images_ = has_images;

    if (cfg_.dark_mode) {
        invert_canvas(canvas);
        // Blit inline book illustrations non-inverted so photos & diagrams stay natural in dark mode!
        if (panel_ == PanelMode::None) {
            for (const auto& di : dark_preserve_imgs) {
                canvas.blit_gray(di.x, di.y, di.gi.width, di.gi.height, di.gi.pixels.data());
                canvas.stroke_rect(di.x - 1, di.y - 1, di.gi.width + 2, di.gi.height + 2, 1, 70);
            }
        }
    }

    display_.present(canvas.data(), do_full ? RefreshMode::FullFlash : RefreshMode::QualityPartial);
}

void ReaderView::render_top_bar(Canvas& canvas) {
    const int W = canvas.width();
    canvas.fill_rect(0, 0, W, 110, 255);
    canvas.fill_rect(0, 108, W, 2, 0);

    font_.draw_text(canvas, 36, 70, "‹ 书架", 32, 0);

    int x_sync  = W - 24 - 84;
    int x_dl    = x_sync - 10 - 128;
    int x_clear = x_dl - 10 - 102;
    int x_bm    = x_clear - 10 - 88;

    int title_max_w = std::max(140, x_bm - 190);
    font_.draw_text_clipped(canvas, 174, 70, title_max_w, book_.title, 30, 0);

    auto draw_btn = [&](int x, int w, const std::string& lbl, bool filled = false) {
        if (filled) {
            canvas.fill_rect(x, 28, w, 54, 0);
            int lw = font_.measure_width(lbl, 22);
            font_.draw_text(canvas, x + (w - lw) / 2, 63, lbl, 22, 255);
        } else {
            canvas.stroke_rect(x, 28, w, 54, 2, 60);
            int lw = font_.measure_width(lbl, 22);
            font_.draw_text(canvas, x + (w - lw) / 2, 63, lbl, 22, 0);
        }
    };

    bool has_bm = (find_current_page_bookmark_idx() >= 0);
    draw_btn(x_bm,     88, has_bm ? "已藏" : "书签", has_bm);
    draw_btn(x_clear, 102, "清缓存");

    auto dl_st = download_mgr_.status_for(book_.book_id);
    std::string dl_txt;
    if (dl_st.state == BookDownloadStatus::State::Downloading) {
        dl_txt = "下载 " + std::to_string(dl_st.done) + "/" + std::to_string(dl_st.total);
    } else if (dl_st.state == BookDownloadStatus::State::Queued) {
        dl_txt = "排队中";
    } else if (api_.is_book_offline(book_.book_id)) {
        dl_txt = "已离线";
    } else {
        dl_txt = "下载整本";
    }
    draw_btn(x_dl,   128, dl_txt);
    draw_btn(x_sync,  84, "同步");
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

    // 6 crisp 300PPI vector icons on bottom toolbar: [目录] [搜本书] [亮度] [Aa排版] [夜间/日间] [刷新]
    auto draw_thick_line = [&](float x0, float y0, float x1, float y1, int thick, uint8_t gray = 0) {
        float dx = x1 - x0, dy = y1 - y0;
        int steps = std::max(1, static_cast<int>(std::ceil(std::sqrt(dx * dx + dy * dy) * 2.0f)));
        int r = thick / 2;
        for (int s = 0; s <= steps; ++s) {
            int px = static_cast<int>(std::lround(x0 + dx * s / steps));
            int py = static_cast<int>(std::lround(y0 + dy * s / steps));
            canvas.fill_rect(px - r, py - r, thick, thick, gray);
        }
    };
    auto draw_ring = [&](int cx, int cy, int r, int thick, float deg_start = 0.0f, float deg_end = 360.0f, uint8_t gray = 0) {
        int steps = std::max(36, r * 8);
        int hr = thick / 2;
        for (int s = 0; s <= steps; ++s) {
            float deg = deg_start + (deg_end - deg_start) * s / steps;
            float rad = deg * 3.14159265f / 180.0f;
            int px = cx + static_cast<int>(std::lround(std::cos(rad) * r));
            int py = cy + static_cast<int>(std::lround(std::sin(rad) * r));
            canvas.fill_rect(px - hr, py - hr, thick, thick, gray);
        }
    };

    const int col_w = W / 6;
    const int iy = top + 180;

    // 0. TOC / List icon (3 dots + 3 crisp horizontal bars)
    {
        int cx = col_w / 2;
        for (int row = -1; row <= 1; ++row) {
            int ry = iy + row * 14;
            canvas.fill_rect(cx - 21, ry - 3, 6, 6, 0);
            canvas.fill_rect(cx - 10, ry - 2, 31, 4, 0);
        }
    }
    // 1. Search / Magnifying glass icon
    {
        int cx = col_w + col_w / 2;
        draw_ring(cx - 4, iy - 4, 15, 4);
        draw_thick_line(static_cast<float>(cx + 7), static_cast<float>(iy + 7),
                        static_cast<float>(cx + 20), static_cast<float>(iy + 20), 4);
    }
    // 2. Brightness / Sun icon (center ring + 8 rays)
    {
        int cx = col_w * 2 + col_w / 2;
        draw_ring(cx, iy, 10, 3);
        for (int k = 0; k < 8; ++k) {
            float rad = k * 3.14159265f / 4.0f;
            draw_thick_line(cx + std::cos(rad) * 15.0f, iy + std::sin(rad) * 15.0f,
                            cx + std::cos(rad) * 22.0f, iy + std::sin(rad) * 22.0f, 3);
        }
    }
    // 3. Typography / "Aa" icon
    {
        int cx = col_w * 3 + col_w / 2;
        int tw = font_.measure_width("Aa", 42, true);
        font_.draw_text(canvas, cx - tw / 2, iy + 15, "Aa", 42, 0, true);
    }
    // 4. Night (crescent moon) / Day (sun outline) toggle icon
    {
        int cx = col_w * 4 + col_w / 2;
        if (cfg_.dark_mode) {
            // In dark mode canvas will be inverted -> draw a bright sun icon to switch back to Day
            draw_ring(cx, iy, 11, 3);
            for (int k = 0; k < 8; ++k) {
                float rad = k * 3.14159265f / 4.0f;
                draw_thick_line(cx + std::cos(rad) * 16.0f, iy + std::sin(rad) * 16.0f,
                                cx + std::cos(rad) * 22.0f, iy + std::sin(rad) * 22.0f, 3);
            }
        } else {
            // Crisp crescent moon (filled outer circle minus offset inner circle)
            const int r = 18;
            const int ox = 9, oy = -6, r2 = 16;
            for (int dy = -r; dy <= r; ++dy) {
                for (int dx = -r; dx <= r; ++dx) {
                    if (dx * dx + dy * dy <= r * r) {
                        int ddx = dx - ox, ddy = dy - oy;
                        if (ddx * ddx + ddy * ddy > r2 * r2) {
                            canvas.set_pixel(cx + dx, iy + dy, 0);
                        }
                    }
                }
            }
        }
    }
    // 5. Full Refresh / Circular arrow icon
    {
        int cx = col_w * 5 + col_w / 2;
        draw_ring(cx, iy, 17, 4, -55.0f, 235.0f);
        // Arrowhead at top-right (-55 deg)
        float ax = cx + std::cos(-55.0f * 3.14159265f / 180.0f) * 17.0f;
        float ay = iy + std::sin(-55.0f * 3.14159265f / 180.0f) * 17.0f;
        draw_thick_line(ax, ay, ax - 11.0f, ay + 2.0f, 4);
        draw_thick_line(ax, ay, ax - 2.0f, ay - 11.0f, 4);
    }
}

void ReaderView::render_typography_panel(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 620;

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
    font_.draw_text(canvas, 56, top + 436, "字体", 30, 0);
    std::string fname = current_font_display_name() + "  ›";
    int fw = font_.measure_width(fname, 30);
    font_.draw_text(canvas, W - 56 - fw, top + 436, fname, 30, 0);

    canvas.draw_hline(56, top + 482, W - 112, 210);

    // Row 5: Reading background color & image entry
    font_.draw_text(canvas, 56, top + 556, "背景", 30, 0);
    std::string bname = current_bg_display_name() + "  ›";
    int bw_txt = font_.measure_width(bname, 30);
    font_.draw_text(canvas, W - 56 - bw_txt, top + 556, bname, 30, 0);
}

void ReaderView::load_bg_options() {
    bg_options_.clear();
    bg_options_.push_back({"无背景图（纯色）", ""});

    auto friendly_name = [](const std::string& filename) -> std::string {
        if (filename == "01_xuanzhi.jpg")  return "宣纸素纹（内置）";
        if (filename == "02_shanshui.jpg") return "淡墨远山（内置）";
        if (filename == "03_bamboo.jpg")   return "素雅竹影（内置）";
        if (filename == "04_plum.jpg")     return "寒梅素笺（内置）";
        size_t dot = filename.rfind('.');
        return (dot != std::string::npos) ? filename.substr(0, dot) : filename;
    };

    auto scan_bg_dir = [&](const std::string& dir_path) {
        DIR* dir = ::opendir(dir_path.c_str());
        if (!dir) return;
        std::vector<std::string> files;
        while (struct dirent* ent = ::readdir(dir)) {
            if (ent->d_name[0] == '.') continue;
            std::string n(ent->d_name);
            std::string low = n;
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto ends = [&](const char* suf) {
                size_t sl = std::strlen(suf);
                return low.size() > sl && low.compare(low.size() - sl, sl, suf) == 0;
            };
            if (ends(".jpg") || ends(".jpeg") || ends(".png") || ends(".bmp")) {
                files.push_back(n);
            }
        }
        ::closedir(dir);
        std::sort(files.begin(), files.end());
        for (const auto& f : files) {
            std::string full = dir_path + "/" + f;
            bool dup = false;
            for (const auto& ex : bg_options_) {
                if (ex.path == full) { dup = true; break; }
            }
            if (!dup) bg_options_.push_back({friendly_name(f), full});
        }
    };

    // Ensure the 4 built-in E-Ink reading backgrounds are always materialized on disk
    // (works even when upgraded via OTA from an older version that didn't unpack data/bg/)
    {
        std::string user_bg_dir = cfg_.data_dir + "/bg";
        ::mkdir(cfg_.data_dir.c_str(), 0755);
        ::mkdir(user_bg_dir.c_str(), 0755);
        for (const auto& asset : kBuiltinBgAssets) {
            std::string dst = user_bg_dir + "/" + asset.filename;
            struct stat st{};
            if (::stat(dst.c_str(), &st) != 0 || st.st_size == 0) {
                std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
                if (ofs.is_open()) {
                    ofs.write(reinterpret_cast<const char*>(asset.data),
                              static_cast<std::streamsize>(asset.len));
                }
            }
        }
    }

    // 1. User & materialized built-in backgrounds in weread4kindle/bg/
    scan_bg_dir(cfg_.data_dir + "/bg");
    // 2. Also scan KUAL extension data/bg if any extra files exist there
    scan_bg_dir("/mnt/us/extensions/weread4kindle/data/bg");
}

std::string ReaderView::current_bg_display_name() const {
    if (cfg_.dark_mode) return "夜间深色";
    if (!cfg_.bg_image.empty()) {
        size_t sl = cfg_.bg_image.rfind('/');
        std::string f = (sl != std::string::npos) ? cfg_.bg_image.substr(sl + 1) : cfg_.bg_image;
        if (f == "01_xuanzhi.jpg")  return "宣纸素纹";
        if (f == "02_shanshui.jpg") return "淡墨远山";
        if (f == "03_bamboo.jpg")   return "素雅竹影";
        if (f == "04_plum.jpg")     return "寒梅素笺";
        size_t dot = f.rfind('.');
        return (dot != std::string::npos) ? f.substr(0, dot) : f;
    }
    if (cfg_.bg_gray >= 250) return "纯白";
    if (cfg_.bg_gray >= 236) return "素灰";
    if (cfg_.bg_gray >= 224) return "柔灰";
    return "暖灰纸";
}

void ReaderView::ensure_bg_image_loaded(int W, int H) {
    if (cfg_.bg_image.empty()) return;
    if (bg_img_cache_path_ == cfg_.bg_image &&
        bg_img_cache_.width == W && bg_img_cache_.height == H) {
        return;
    }
    GrayImage gi;
    if (load_eink_image(cfg_.bg_image, W, H, gi, ImageFitMode::Cover)) {
        // Analyze tonal range so both ultra-pale built-in stationery and dark user photos
        // render with crisp, clearly visible 16-level E-Ink contrast while keeping black text sharp.
        uint8_t min_p = 255;
        for (size_t i = 0; i < gi.pixels.size(); i += 13) {
            if (gi.pixels[i] < min_p) min_p = gi.pixels[i];
        }
        if (min_p >= 185 && min_p < 250) {
            // Very pale stationery (e.g. built-in Xuan paper / ink wash): preserve pure white (>=250)
            // and deepen the faint ink strokes into [115..238] so they are clearly visible on 16-level E-Ink!
            int span = std::max(1, 250 - static_cast<int>(min_p));
            for (uint8_t& p : gi.pixels) {
                if (p >= 250) {
                    p = 255;
                } else {
                    int t = (static_cast<int>(p) - static_cast<int>(min_p)) * 123 / span;
                    p = static_cast<uint8_t>(std::clamp(115 + t, 115, 238));
                }
            }
        } else if (min_p < 140) {
            // Dark user-uploaded photo: lift gently into [155..255] so artwork stays clear & text stays legible
            for (uint8_t& p : gi.pixels) {
                p = static_cast<uint8_t>(155 + (static_cast<int>(p) * 100) / 255);
            }
        }
        bg_img_cache_ = std::move(gi);
        bg_img_cache_path_ = cfg_.bg_image;
    } else {
        bg_img_cache_ = GrayImage{};
        bg_img_cache_path_.clear();
    }
}

void ReaderView::fill_reading_bg(Canvas& canvas) {
    if (cfg_.dark_mode) {
        canvas.clear(255); // Will be inverted to pure black at end of render()
        return;
    }
    if (!cfg_.bg_image.empty()) {
        ensure_bg_image_loaded(canvas.width(), canvas.height());
        if (bg_img_cache_.width == canvas.width() && bg_img_cache_.height == canvas.height()) {
            canvas.blit_gray(0, 0, bg_img_cache_.width, bg_img_cache_.height, bg_img_cache_.pixels.data());
            return;
        }
    }
    canvas.clear(static_cast<uint8_t>(std::clamp(cfg_.bg_gray, 180, 255)));
}

void ReaderView::fill_reading_bg_rect(Canvas& canvas, int rx, int ry, int rw, int rh) {
    if (cfg_.dark_mode) {
        canvas.fill_rect(rx, ry, rw, rh, 255);
        return;
    }
    if (!cfg_.bg_image.empty()) {
        ensure_bg_image_loaded(canvas.width(), canvas.height());
        if (bg_img_cache_.width == canvas.width() && bg_img_cache_.height == canvas.height()) {
            int x0 = std::max(0, rx), y0 = std::max(0, ry);
            int x1 = std::min(canvas.width(), rx + rw), y1 = std::min(canvas.height(), ry + rh);
            for (int y = y0; y < y1; ++y) {
                const uint8_t* src_row = bg_img_cache_.pixels.data() + static_cast<size_t>(y) * bg_img_cache_.width;
                for (int x = x0; x < x1; ++x) {
                    canvas.set_pixel(x, y, src_row[x]);
                }
            }
            return;
        }
    }
    canvas.fill_rect(rx, ry, rw, rh, static_cast<uint8_t>(std::clamp(cfg_.bg_gray, 180, 255)));
}

void ReaderView::render_bg_panel(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 668;
    constexpr int kBgPerPage = 4;

    canvas.fill_rect(0, top, W, H - top, 255);
    canvas.fill_rect(0, top, W, 2, 0);

    // Header: [‹ 返回排版] | 阅读背景 | [Wi-Fi 传图] | [完成]
    font_.draw_text(canvas, 44, top + 56, "‹ 返回排版", 26, 40);
    int tw = font_.measure_width("阅读背景", 30);
    font_.draw_text(canvas, (W - tw) / 2 - 48, top + 56, "阅读背景", 30, 0, true);
    int wbx = W - 332;
    canvas.fill_rect(wbx, top + 20, 174, 48, 242);
    canvas.stroke_rect(wbx, top + 20, 174, 48, 2, 0);
    int wbw = font_.measure_width("Wi-Fi 传图", 22);
    font_.draw_text(canvas, wbx + (174 - wbw) / 2, top + 52, "Wi-Fi 传图", 22, 0, true);
    int cw = font_.measure_width("完成", 26);
    font_.draw_text(canvas, W - 44 - cw, top + 56, "完成", 26, 0);
    canvas.draw_hline(40, top + 84, W - 80, 200);

    // Row 1: 4 solid background shade pills
    font_.draw_text(canvas, 56, top + 148, "底色", 28, 0);
    static const int kShades[4] = {255, 242, 230, 216};
    static const char* kShadeNames[4] = {"纯白", "素灰", "柔灰", "暖灰纸"};
    int gap = 16;
    int sw = (W - 180 - 48 - gap * 3) / 4;
    for (int i = 0; i < 4; ++i) {
        int sx = 180 + i * (sw + gap);
        int sy = top + 106;
        bool active = (!cfg_.dark_mode && cfg_.bg_image.empty() && cfg_.bg_gray == kShades[i]);
        canvas.fill_rect(sx, sy, sw, 64, static_cast<uint8_t>(kShades[i]));
        canvas.stroke_rect(sx, sy, sw, 64, active ? 4 : 2, active ? 0 : 120);
        int lw = font_.measure_width(kShadeNames[i], 24, active);
        font_.draw_text(canvas, sx + (sw - lw) / 2, sy + 42, kShadeNames[i], 24, 0, active);
    }
    canvas.draw_hline(56, top + 190, W - 112, 200);

    // Rows 2..5: Background images list (4 per page)
    size_t start = static_cast<size_t>(bg_page_ * kBgPerPage);
    size_t end = std::min(bg_options_.size(), start + kBgPerPage);
    for (size_t i = start; i < end; ++i) {
        int row = static_cast<int>(i - start);
        int ry = top + 204 + row * 94;
        const auto& opt = bg_options_[i];
        bool is_active = (!cfg_.dark_mode && cfg_.bg_image == opt.path);

        font_.draw_text_clipped(canvas, 56, ry + 58, W - 260, opt.name, 28, 0, is_active);
        if (is_active) {
            int bx = W - 196, by = ry + 20, bw = 140, bh = 50;
            canvas.fill_rect(bx, by, bw, bh, 0);
            int lw = font_.measure_width("使用中", 24);
            font_.draw_text(canvas, bx + (bw - lw) / 2, by + 34, "使用中", 24, 255);
        } else {
            int lw = font_.measure_width("选用", 25);
            font_.draw_text(canvas, W - 76 - lw, ry + 58, "选用", 25, 60);
        }
        canvas.draw_hline(56, ry + 92, W - 112, 225);
    }

    // Footer pager + custom folder hint
    int max_pages = std::max(1, static_cast<int>((bg_options_.size() + kBgPerPage - 1) / kBgPerPage));
    if (max_pages > 1) {
        std::string pinfo = std::to_string(bg_page_ + 1) + " / " + std::to_string(max_pages);
        int pw = font_.measure_width(pinfo, 24);
        font_.draw_text(canvas, (W - pw) / 2, H - 30, pinfo, 24, 80);
        if (bg_page_ > 0) font_.draw_text(canvas, 56, H - 30, "‹ 上一页", 24, 0);
        if (bg_page_ + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 24);
            font_.draw_text(canvas, W - 56 - nw, H - 30, "下一页 ›", 24, 0);
        }
    } else {
        std::string hint = "支持将自定义图片放入 weread4kindle/bg/ 目录";
        int hw = font_.measure_width(hint, 22);
        font_.draw_text(canvas, (W - hw) / 2, H - 30, hint, 22, 100);
    }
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

    // Top-left 3 tabs: [目录]  [书签]  [笔记]
    font_.draw_text(canvas, 40, 78, "目录", 36, toc_tab_ == TocTab::Chapters ? 0 : 120, toc_tab_ == TocTab::Chapters);
    std::string bm_tab = bookmarks_.empty() ? "书签" : ("书签(" + std::to_string(bookmarks_.size()) + ")");
    font_.draw_text(canvas, 152, 78, bm_tab, 36, toc_tab_ == TocTab::Bookmarks ? 0 : 120, toc_tab_ == TocTab::Bookmarks);
    std::string note_tab = notes_loaded_ ? ("笔记(" + std::to_string(notes_.size()) + ")") : "笔记";
    font_.draw_text(canvas, 312, 78, note_tab, 36, toc_tab_ == TocTab::Notes ? 0 : 120, toc_tab_ == TocTab::Notes);

    if (toc_tab_ == TocTab::Chapters) {
        canvas.fill_rect(40, 102, 74, 6, 0);
    } else if (toc_tab_ == TocTab::Bookmarks) {
        canvas.fill_rect(152, 102, std::max(74, font_.measure_width(bm_tab, 36)), 6, 0);
    } else {
        canvas.fill_rect(312, 102, std::max(74, font_.measure_width(note_tab, 36)), 6, 0);
    }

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
    if (toc_tab_ == TocTab::Notes) {
        int x_n_cur  = x_close - 14 - 104;
        int x_n_mode = x_n_cur - 12 - 118;
        int x_n_pdf  = x_n_mode - 12 - 142;
        draw_hdr_btn(x_n_pdf,  142, "导出PDF", false);
        draw_hdr_btn(x_n_mode, 118, notes_sort_by_time_ ? "按时间" : "按章节", notes_sort_by_time_);
        draw_hdr_btn(x_n_cur,  104, "刷新", false);
        draw_hdr_btn(x_close,   96, "关闭", false);
    } else if (toc_tab_ == TocTab::Bookmarks) {
        bool has_cur_bm = (find_current_page_bookmark_idx() >= 0);
        draw_hdr_btn(x_mode, 156, "同步云端", false);
        draw_hdr_btn(x_cur,  124, has_cur_bm ? "删本页" : "+本页", has_cur_bm);
        draw_hdr_btn(x_close, 96, "关闭", false);
    } else {
        if (has_hier) {
            draw_hdr_btn(x_mode, 156, toc_top_only_ ? "展开全部" : "只看一级", toc_top_only_);
        }
        draw_hdr_btn(x_cur,   124, "当前章", false);
        draw_hdr_btn(x_close,  96, "关闭",   false);
    }
    canvas.fill_rect(0, 112, W, 3, 0);

    if (toc_tab_ == TocTab::Bookmarks) {
        int bm_per_page = std::max(5, (H - 232) / 168);
        int max_bp = std::max(1, static_cast<int>((bookmarks_.size() + bm_per_page - 1) / bm_per_page));
        if (bookmarks_page_ >= max_bp) bookmarks_page_ = max_bp - 1;
        if (bookmarks_.empty()) {
            font_.draw_text(canvas, 56, 220, "本书暂无书签", 34, 60);
            font_.draw_text(canvas, 56, 276, "提示：阅读时点击屏幕右上角，或点顶部「书签」按钮即可收藏当前页", 26, 110);
        } else {
            size_t start = static_cast<size_t>(bookmarks_page_ * bm_per_page);
            size_t end = std::min(bookmarks_.size(), start + bm_per_page);
            for (size_t bi = start; bi < end; ++bi) {
                const auto& bm = bookmarks_[bi];
                int row = static_cast<int>(bi - start);
                int top = 122 + row * 168;

                std::string hdr = bm.chapter_title.empty() ? "书签" : bm.chapter_title;
                if (bm.created_at > 0) {
                    std::time_t tt = static_cast<std::time_t>(bm.created_at);
                    std::tm tmb{};
                    localtime_r(&tt, &tmb);
                    char dbuf[24];
                    std::strftime(dbuf, sizeof(dbuf), "%m-%d %H:%M", &tmb);
                    hdr += "  ·  " + std::string(dbuf);
                }
                font_.draw_text_clipped(canvas, 56, top + 48, W - 224, hdr, 28, 0, true);
                if (!bm.snippet.empty()) {
                    font_.draw_text_clipped(canvas, 56, top + 102, W - 224, bm.snippet, 26, 60);
                }
                // Right-side [删除] button
                int dx = W - 136;
                canvas.stroke_rect(dx, top + 48, 92, 52, 2, 100);
                int dw = font_.measure_width("删除", 24);
                font_.draw_text(canvas, dx + (92 - dw) / 2, top + 83, "删除", 24, 50);
                canvas.draw_hline(56, top + 162, W - 112, 210);
            }
        }

        canvas.draw_hline(0, H - 110, W, 140);
        std::string pinfo = std::to_string(bookmarks_page_ + 1) + " / " + std::to_string(max_bp);
        int pw = font_.measure_width(pinfo, 32);
        font_.draw_text(canvas, (W - pw) / 2, H - 42, pinfo, 32, 0);
        if (bookmarks_page_ > 0) font_.draw_text(canvas, 56, H - 42, "‹ 上一页", 32, 0);
        if (bookmarks_page_ + 1 < max_bp) {
            int nw = font_.measure_width("下一页 ›", 32);
            font_.draw_text(canvas, W - 56 - nw, H - 42, "下一页 ›", 32, 0);
        }
        return;
    }

    if (toc_tab_ == TocTab::Notes) {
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
                    std::string th = "想法：" + n.thought;
                    int th_max_w = W - 112;
                    size_t pos = 0;
                    int th_y = y_cur + 6;
                    for (int ln = 0; ln < 2 && pos < th.size(); ++ln) {
                        size_t ls = pos;
                        int cw = 0;
                        while (pos < th.size()) {
                            size_t prev = pos;
                            uint32_t cp = utf8_next(th, pos);
                            if (cp == 0) break;
                            if (cp == '\n') break;
                            if (cp == '\r') continue;
                            int adv = font_.get_glyph(cp, 28, true).advance_x;
                            if (cw + adv > th_max_w && prev > ls) { pos = prev; break; }
                            cw += adv;
                        }
                        std::string seg = th.substr(ls, pos - ls);
                        while (!seg.empty() && (seg.back() == '\n' || seg.back() == '\r')) seg.pop_back();
                        if (ln == 1 && pos < th.size()) {
                            font_.draw_text_clipped(canvas, 56, th_y, th_max_w, seg + "…", 28, 0, true);
                        } else {
                            font_.draw_text(canvas, 56, th_y, seg, 28, 0, true);
                        }
                        th_y += 38;
                    }
                }
                canvas.draw_hline(56, top + 194, W - 112, 200);
            }
        }

        canvas.draw_hline(0, H - 110, W, 140);
        if (!notes_status_.empty() && !notes_.empty()) {
            int sw = font_.measure_width(notes_status_, 22);
            font_.draw_text_clipped(canvas, std::max(40, (W - sw) / 2), H - 78, W - 80, notes_status_, 22, 20);
        }
        std::string pinfo = std::to_string(notes_page_ + 1) + " / " + std::to_string(max_np);
        int pw = font_.measure_width(pinfo, 32);
        font_.draw_text(canvas, (W - pw) / 2, H - 38, pinfo, 32, 0);
        if (notes_page_ > 0) font_.draw_text(canvas, 56, H - 38, "‹ 上一页", 32, 0);
        if (notes_page_ + 1 < max_np) {
            int nw = font_.measure_width("下一页 ›", 32);
            font_.draw_text(canvas, W - 56 - nw, H - 38, "下一页 ›", 32, 0);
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

namespace {
// Crisp vector circular rotate icon (counter-clockwise or clockwise) drawn directly on Canvas
void draw_rotate_icon(Canvas& canvas, int cx, int cy, int r, bool clockwise) {
    // Draw 270-degree arc (3px thick) leaving an opening at the top-left/top-right for the arrow
    const double start_deg = clockwise ? -55.0 : -125.0;
    const double end_deg   = clockwise ? 225.0 : 125.0; //Wait: let's sweep cleanly
    (void)start_deg; (void)end_deg;
    for (int deg = 0; deg < 265; deg += 2) {
        double a_deg = clockwise ? (-65.0 - deg) : (-115.0 + deg);
        double rad = a_deg * 3.14159265358979 / 180.0;
        for (int dr = -1; dr <= 1; ++dr) {
            int px = cx + static_cast<int>(std::round((r + dr) * std::cos(rad)));
            int py = cy + static_cast<int>(std::round((r + dr) * std::sin(rad)));
            canvas.fill_rect(px, py, 2, 2, 0);
        }
    }
    // Crisp triangular arrowhead at the leading tip of the arc
    double tip_deg = clockwise ? -60.0 : -120.0;
    double rad = tip_deg * 3.14159265358979 / 180.0;
    int tx = cx + static_cast<int>(std::round(r * std::cos(rad)));
    int ty = cy + static_cast<int>(std::round(r * std::sin(rad)));
    // Draw bold 9px arrowhead pointing along tangent
    int dir = clockwise ? 1 : -1;
    for (int k = 0; k <= 8; ++k) {
        canvas.fill_rect(tx - dir * k, ty - k / 2, 2, 2, 0);
        canvas.fill_rect(tx - dir * (k / 2), ty + k / 2, 2, 2, 0);
    }
    canvas.fill_rect(tx - dir * 2, ty - 2, 5, 5, 0);
}
} // namespace

void ReaderView::render_image_viewer(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int nav_h = 72;
    const int bar_h = 112;
    const int bottom_h = nav_h + bar_h;
    const int view_w = W - 16;
    const int view_h = H - bottom_h - 16;
    canvas.clear(255);

    std::string cache_key = viewer_img_url_ + "|" + std::to_string(viewer_rotation_) + "|" +
                            (viewer_fit_width_ ? "W" : "C") + "|" + std::to_string(viewer_zoom_pct_) + "|" +
                            (viewer_high_contrast_ ? "H" : "N");
    bool loaded = (cache_key == viewer_cache_key_ && !viewer_cached_img_.pixels.empty());
    if (!loaded) {
        std::string img_path;
        ImageFitMode fit_mode = (viewer_fit_width_ && viewer_zoom_pct_ == 100)
            ? ImageFitMode::FitWidth : ImageFitMode::Contain;
        int base_w = (viewer_fit_width_ && viewer_zoom_pct_ == 100) ? (W - 16) : (W - 24);
        int base_h = (viewer_fit_width_ && viewer_zoom_pct_ == 100) ? view_h : (H - bottom_h - 24);
        int target_w = base_w * viewer_zoom_pct_ / 100;
        int target_h = base_h * viewer_zoom_pct_ / 100;
        GrayImage gi;
        bool got_vimg = (viewer_img_url_ == "__book_cover__")
            ? (api_.fetch_cover(book_.book_id, book_.cover_url, img_path, true) ||
               !(img_path = api_.cached_cover_path(book_.book_id, true)).empty())
            : api_.fetch_image(book_.book_id, viewer_img_url_, img_path);
        if (got_vimg &&
            load_eink_image(img_path, target_w, target_h, gi, fit_mode,
                            viewer_rotation_, true, viewer_high_contrast_)) {
            viewer_cached_img_ = std::move(gi);
            viewer_cache_key_ = cache_key;
            loaded = true;
        } else {
            viewer_cached_img_ = GrayImage{};
            viewer_cache_key_.clear();
        }
    }

    if (loaded) {
        const GrayImage& gi = viewer_cached_img_;
        viewer_img_total_w_ = gi.width;
        viewer_img_total_h_ = gi.height;

        int max_sx = std::max(0, gi.width - view_w);
        int max_sy = std::max(0, gi.height - view_h);
        if (viewer_center_pan_) {
            viewer_scroll_x_ = max_sx / 2;
            viewer_scroll_y_ = max_sy / 2;
            viewer_center_pan_ = false;
        }
        viewer_scroll_x_ = std::clamp(viewer_scroll_x_, 0, max_sx);
        viewer_scroll_y_ = std::clamp(viewer_scroll_y_, 0, max_sy);

        int sx = (gi.width > view_w) ? viewer_scroll_x_ : 0;
        int sy = (gi.height > view_h) ? viewer_scroll_y_ : 0;
        int slice_w = std::min(view_w, gi.width - sx);
        int slice_h = std::min(view_h, gi.height - sy);
        int dx = (gi.width > view_w) ? 8 : ((W - slice_w) / 2);
        int dy = (gi.height > view_h) ? 8 : ((H - bottom_h - slice_h) / 2);

        for (int row = 0; row < slice_h; ++row) {
            std::memcpy(canvas.data() + static_cast<size_t>(dy + row) * W + dx,
                        gi.pixels.data() + static_cast<size_t>(sy + row) * gi.width + sx,
                        static_cast<size_t>(slice_w));
        }

        // Vertical scrollbar on right edge when image taller than viewport
        if (max_sy > 0) {
            int sb_h = std::max(36, view_h * view_h / gi.height);
            int sb_y = 8 + (view_h - sb_h) * viewer_scroll_y_ / std::max(1, max_sy);
            canvas.fill_rect(W - 8, 8, 4, view_h, 210);
            canvas.fill_rect(W - 8, sb_y, 4, sb_h, 0);
        }
        // Horizontal scrollbar on bottom edge of image area when image wider than viewport
        if (max_sx > 0) {
            int sb_w = std::max(48, view_w * view_w / gi.width);
            int sb_x = 8 + (view_w - sb_w) * viewer_scroll_x_ / std::max(1, max_sx);
            canvas.fill_rect(8, H - bottom_h - 8, view_w, 4, 210);
            canvas.fill_rect(sb_x, H - bottom_h - 8, sb_w, 4, 0);
        }
    } else {
        viewer_img_total_w_ = 0;
        viewer_img_total_h_ = 0;
        std::string ph = "图片加载失败";
        int pw = font_.measure_width(ph, 34);
        font_.draw_text(canvas, (W - pw) / 2, (H - bottom_h) / 2, ph, 34, 0);
    }

    // Upper navigation & rotate strip: [ ‹ 上一张 ]  [ ↺ ]   第 1 / 3 张   [ ↻ ]  [ 下一张 › ]
    int nav_y = H - bottom_h;
    canvas.fill_rect(0, nav_y, W, nav_h, 255);
    canvas.draw_hline(0, nav_y, W, 160);
    int total_imgs = std::max(1, static_cast<int>(viewer_img_urls_.size()));
    bool has_prev = (viewer_img_idx_ > 0);
    bool has_next = (viewer_img_idx_ + 1 < total_imgs);
    font_.draw_text(canvas, 36, nav_y + 48, "‹ 上一张", 28, has_prev ? 0 : 180);

    // Left rotate icon button (around x = W * 30%)
    int lrx = W * 30 / 100;
    int rcy = nav_y + nav_h / 2;
    canvas.stroke_rect(lrx - 32, rcy - 24, 64, 48, 2, 120);
    draw_rotate_icon(canvas, lrx, rcy, 14, false);

    // Center counter (+ zoom badge if zoomed)
    std::string cnt_str = "第 " + std::to_string(viewer_img_idx_ + 1) + " / " + std::to_string(total_imgs) + " 张";
    if (viewer_zoom_pct_ == 150) cnt_str += " · 1.5x";
    else if (viewer_zoom_pct_ == 200) cnt_str += " · 2x";
    int cnt_w = font_.measure_width(cnt_str, 26);
    font_.draw_text(canvas, (W - cnt_w) / 2, nav_y + 47, cnt_str, 26, 40);

    // Right rotate icon button (around x = W * 70%)
    int rrx = W * 70 / 100;
    canvas.stroke_rect(rrx - 32, rcy - 24, 64, 48, 2, 120);
    draw_rotate_icon(canvas, rrx, rcy, 14, true);

    int nxt_w = font_.measure_width("下一张 ›", 28);
    font_.draw_text(canvas, W - 36 - nxt_w, nav_y + 48, "下一张 ›", 28, has_next ? 0 : 180);

    // Crisp 5-column action bar: [ 适应宽度 ] | [ 1.5x ] | [ 2x ] | [ 增强对比 ] | [ 关闭 ]
    int bar_y = H - bar_h;
    int col_w = W / 5;
    canvas.fill_rect(0, bar_y, W, bar_h, 255);
    canvas.fill_rect(0, bar_y, W, 3, 0);
    for (int i = 1; i < 5; ++i) {
        canvas.fill_rect(col_w * i - 1, bar_y + 20, 2, bar_h - 40, 140);
    }

    const char* labels[5] = {"适应宽度", "1.5倍", "2倍", "增强对比", "关闭"};
    for (int i = 0; i < 5; ++i) {
        int cx = col_w * i;
        int cw = (i == 4) ? (W - cx) : col_w;
        bool active = (i == 0 && viewer_fit_width_ && viewer_zoom_pct_ == 100) ||
                      (i == 1 && viewer_zoom_pct_ == 150) ||
                      (i == 2 && viewer_zoom_pct_ == 200) ||
                      (i == 3 && viewer_high_contrast_);
        if (active) {
            canvas.fill_rect(cx + 8, bar_y + 18, cw - 16, bar_h - 36, 0);
        }
        int tw = font_.measure_width(labels[i], 30);
        font_.draw_text(canvas, cx + (cw - tw) / 2, bar_y + 68, labels[i], 30, active ? 255 : 0);
    }
}

void ReaderView::open_book_detail() {
    panel_ = PanelMode::BookDetail;
    detail_intro_page_ = 0;
    if (book_detail_.book.book_id != book_.book_id) {
        book_detail_ = BookDetailInfo{};
        book_detail_.book = book_;
        if (!api_.fetch_book_info(book_.book_id, book_detail_)) {
            book_detail_.book = book_;
        } else {
            if (book_detail_.book.title.empty()) book_detail_.book.title = book_.title;
            if (book_detail_.book.author.empty()) book_detail_.book.author = book_.author;
            if (book_detail_.book.cover_url.empty()) book_detail_.book.cover_url = book_.cover_url;
        }
    }
    detail_intro_lines_.clear();
    std::string intro = book_detail_.intro.empty() ? "暂无本书简介。" : book_detail_.intro;
    int max_w = std::max(300, display_.width() - 112);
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

void ReaderView::render_book_detail(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    font_.draw_text(canvas, 40, 74, "‹ 返回阅读", 36, 0);
    std::string hdr = "书籍详情";
    int hw = font_.measure_width(hdr, 36, true);
    font_.draw_text(canvas, (W - hw) / 2, 74, hdr, 36, 0, true);
    int tocw = font_.measure_width("查看目录 ›", 30);
    font_.draw_text(canvas, W - 44 - tocw, 74, "查看目录 ›", 30, 0);
    canvas.fill_rect(0, 114, W, 3, 0);

    const int cov_x = 56, cov_y = 148, cov_w = 224, cov_h = 314;
    GrayImage cov_img;
    bool has_cov = false;
    if (!book_detail_.book.cover_url.empty()) {
        std::string cov_path = api_.cached_cover_path(book_detail_.book.book_id, true);
        if (cov_path.empty()) {
            api_.fetch_cover(book_detail_.book.book_id, book_detail_.book.cover_url, cov_path, true);
        }
        if (!cov_path.empty() && load_eink_image(cov_path, cov_w, cov_h, cov_img, ImageFitMode::Cover)) {
            has_cov = true;
        }
    }
    if (has_cov && !cfg_.dark_mode) {
        canvas.blit_gray(cov_x, cov_y, cov_img.width, cov_img.height, cov_img.pixels.data());
    } else if (!has_cov) {
        canvas.fill_rect(cov_x, cov_y, cov_w, cov_h, 236);
        font_.draw_text_clipped(canvas, cov_x + 18, cov_y + 166, cov_w - 36, book_detail_.book.title, 28, 50);
    }
    canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 2, 40);

    int tx = cov_x + cov_w + 36;
    int tw_max = W - tx - 48;
    int ty = cov_y + 44;
    font_.draw_text_clipped(canvas, tx, ty, tw_max, book_detail_.book.title, 38, 0, true);
    ty += 56;
    if (!book_detail_.book.author.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "作者：" + book_detail_.book.author, 28, 35);
        ty += 44;
    }
    if (!book_detail_.category.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, "分类：" + book_detail_.category, 26, 60);
        ty += 40;
    }
    if (!book_detail_.publisher.empty()) {
        std::string pub = "出版：" + book_detail_.publisher;
        if (!book_detail_.publish_time.empty()) pub += " · " + book_detail_.publish_time;
        font_.draw_text_clipped(canvas, tx, ty, tw_max, pub, 26, 60);
        ty += 40;
    }
    std::string meta2;
    if (book_detail_.word_count > 0) {
        char wbuf[32];
        if (book_detail_.word_count >= 10000) {
            std::snprintf(wbuf, sizeof(wbuf), "%.1f 万字", book_detail_.word_count / 10000.0);
        } else {
            std::snprintf(wbuf, sizeof(wbuf), "%d 字", book_detail_.word_count);
        }
        meta2 = wbuf;
    }
    if (book_detail_.rating_pct > 0) {
        if (!meta2.empty()) meta2 += " · ";
        meta2 += "推荐值 " + std::to_string(book_detail_.rating_pct) + "%";
        if (book_detail_.rating_count > 0) {
            char rbuf[32];
            if (book_detail_.rating_count >= 10000) {
                std::snprintf(rbuf, sizeof(rbuf), " (%.1f万人点评)", book_detail_.rating_count / 10000.0);
            } else {
                std::snprintf(rbuf, sizeof(rbuf), " (%d人点评)", book_detail_.rating_count);
            }
            meta2 += rbuf;
        }
    }
    if (!meta2.empty()) {
        font_.draw_text_clipped(canvas, tx, ty, tw_max, meta2, 25, 30);
        ty += 38;
    }
    int64_t total_book_sec = book_.reading_time_sec + sync_.total_session_seconds();
    if (total_book_sec >= 60) {
        int64_t mins = total_book_sec / 60;
        std::string rtxt = "本书已读：";
        if (mins >= 60) {
            rtxt += std::to_string(mins / 60) + "小时" + std::to_string(mins % 60) + "分";
        } else {
            rtxt += std::to_string(mins) + "分钟";
        }
        font_.draw_text_clipped(canvas, tx, ty, tw_max, rtxt, 25, 60);
    }

    canvas.draw_hline(56, 494, W - 112, 180);
    font_.draw_text(canvas, 56, 540, "内容简介", 34, 0, true);

    const int intro_top = 588;
    const int intro_per_page = std::max(4, (H - intro_top - 84) / 48);
    const int max_pages = std::max(1, static_cast<int>((detail_intro_lines_.size() + intro_per_page - 1) / intro_per_page));
    detail_intro_page_ = std::clamp(detail_intro_page_, 0, max_pages - 1);

    size_t start = static_cast<size_t>(detail_intro_page_ * intro_per_page);
    size_t end = std::min(detail_intro_lines_.size(), start + static_cast<size_t>(intro_per_page));
    int iy = intro_top;
    for (size_t i = start; i < end; ++i) {
        font_.draw_text(canvas, 56, iy, detail_intro_lines_[i], 32, 30);
        iy += 48;
    }

    if (max_pages > 1) {
        canvas.draw_hline(56, H - 86, W - 112, 200);
        std::string pinfo = std::to_string(detail_intro_page_ + 1) + " / " + std::to_string(max_pages);
        int pw = font_.measure_width(pinfo, 26);
        font_.draw_text(canvas, (W - pw) / 2, H - 34, pinfo, 26, 60);
        if (detail_intro_page_ > 0) font_.draw_text(canvas, 56, H - 34, "‹ 上一页", 28, 0);
        if (detail_intro_page_ + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 28);
            font_.draw_text(canvas, W - 56 - nw, H - 34, "下一页 ›", 28, 0);
        }
    }

    if (cfg_.dark_mode) {
        invert_canvas(canvas);
        if (has_cov) {
            canvas.blit_gray(cov_x, cov_y, cov_img.width, cov_img.height, cov_img.pixels.data());
            canvas.stroke_rect(cov_x, cov_y, cov_w, cov_h, 2, 120);
        }
    }
}

void ReaderView::open_book_search() {
    if (!pinyin_.ready()) pinyin_.init(cfg_.data_dir);
    if (!bs_history_loaded_) load_bs_history();
    panel_ = PanelMode::BookSearch;
    bs_kb_visible_ = true;
    bs_kb_.reset(true);
    bs_fast_kb_dirty_ = false;
    dirty_ = true;
}

void ReaderView::load_bs_history() {
    bs_history_loaded_ = true;
    bs_history_.clear();
    std::ifstream ifs(cfg_.data_dir + "/book_search_history.json");
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_array()) return;
    for (const auto& it : j.as_array()) {
        std::string s = it.as_string();
        if (!s.empty() && bs_history_.size() < 6) bs_history_.push_back(std::move(s));
    }
}

void ReaderView::save_bs_history() const {
    Json arr = Json::array();
    for (const auto& s : bs_history_) arr.push_back(s);
    std::ofstream ofs(cfg_.data_dir + "/book_search_history.json");
    if (ofs.is_open()) ofs << arr.dump();
}

void ReaderView::record_bs_history(const std::string& q) {
    if (q.empty()) return;
    if (!bs_history_loaded_) load_bs_history();
    bs_history_.erase(std::remove(bs_history_.begin(), bs_history_.end(), q), bs_history_.end());
    bs_history_.insert(bs_history_.begin(), q);
    if (bs_history_.size() > 6) bs_history_.resize(6);
    save_bs_history();
}

void ReaderView::run_book_search(bool hide_kb) {
    bs_kb_.flush_composing(bs_query_);
    bs_fast_kb_dirty_ = false;
    bs_page_ = 0;
    bs_status_.clear();
    if (bs_query_.empty()) {
        bs_hits_.clear();
        dirty_ = true;
        return;
    }

    if (hide_kb) record_bs_history(bs_query_);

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
    KbEvent ke = bs_kb_.handle_tap(x, y, display_.width(), display_.height(), bs_query_);
    if (ke == KbEvent::ComposingChanged) {
        dirty_ = true;
        bs_fast_kb_dirty_ = true;
    } else if (ke == KbEvent::ModeChanged) {
        dirty_ = true;
        bs_fast_kb_dirty_ = false;
    } else if (ke == KbEvent::TextChanged) {
        if (bs_query_.empty()) {
            bs_hits_.clear();
            bs_status_.clear();
            dirty_ = true;
            bs_fast_kb_dirty_ = false;
        } else if (!bs_kb_.has_composing() && (bs_kb_.is_chinese_mode() || bs_query_.size() >= 2)) {
            run_book_search(false);
        } else {
            dirty_ = true;
            bs_fast_kb_dirty_ = true;
        }
    } else if (ke == KbEvent::Dismiss) {
        bs_kb_visible_ = false;
        dirty_ = true;
        bs_fast_kb_dirty_ = false;
    } else if (ke == KbEvent::Submit) {
        run_book_search(true);
    }
}

void ReaderView::jump_to_search_hit(const BookSearchHit& hit, int hit_idx, bool preserve_jump_back) {
    int ch_idx = -1;
    for (int i = 0; i < static_cast<int>(chapters_.size()); ++i) {
        if (chapters_[static_cast<size_t>(i)].chapter_uid == hit.chapter_uid) {
            ch_idx = i;
            break;
        }
    }
    if (ch_idx < 0) return;

    // Save original reading position once so user can 1-tap [返回原处] even after shuttling across multiple hits!
    if (!preserve_jump_back || !has_jump_back_) {
        jump_back_chapter_ = cur_chapter_pos_;
        jump_back_page_ = cur_page_;
        has_jump_back_ = true;
    }
    bs_active_hit_idx_ = hit_idx;
    bs_highlight_query_ = hit.keyword;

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

void ReaderView::sort_book_notes() {
    if (notes_sort_by_time_) {
        // Newest first (by creation time descending)
        std::sort(notes_.begin(), notes_.end(), [](const BookNoteItem& a, const BookNoteItem& b) {
            if (a.create_time != b.create_time) return a.create_time > b.create_time;
            return a.chapter_uid < b.chapter_uid;
        });
        return;
    }
    // Strict book order: chapter order -> in-chapter range_start -> create_time ascending
    std::map<int, int> ch_order;
    for (size_t i = 0; i < chapters_.size(); ++i) {
        ch_order[chapters_[i].chapter_uid] = static_cast<int>(i);
    }
    std::sort(notes_.begin(), notes_.end(), [&](const BookNoteItem& a, const BookNoteItem& b) {
        int oa = ch_order.count(a.chapter_uid) ? ch_order[a.chapter_uid] : 999999;
        int ob = ch_order.count(b.chapter_uid) ? ch_order[b.chapter_uid] : 999999;
        if (oa != ob) return oa < ob;
        if (a.range_start >= 0 && b.range_start >= 0 && a.range_start != b.range_start) {
            return a.range_start < b.range_start;
        }
        return a.create_time < b.create_time;
    });
}

void ReaderView::load_book_notes(bool force_reload) {
    if (notes_loaded_ && !force_reload) return;
    notes_status_.clear();
    notes_page_ = 0;
    std::string err;
    if (api_.fetch_book_notes(book_.book_id, chapters_, notes_, &err)) {
        notes_loaded_ = true;
        sort_book_notes();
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

bool ReaderView::export_notes_to_pdf() {
    if (!notes_loaded_) load_book_notes(false);
    if (notes_.empty()) {
        notes_status_ = "本书暂无笔记可导出";
        return false;
    }

    // Determine output directory: Kindle native /mnt/us/documents/ when present, else cfg_.data_dir
    std::string out_dir = cfg_.data_dir;
    std::string short_dir = cfg_.data_dir;
    struct stat st{};
    if (::stat("/mnt/us/documents", &st) == 0 && S_ISDIR(st.st_mode)) {
        out_dir = "/mnt/us/documents";
        short_dir = "documents";
    }

    // Sanitize book title into a safe FAT32/UTF-8 filename
    std::string safe_title;
    for (unsigned char c : book_.title) {
        if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            safe_title.push_back('_');
        } else {
            safe_title.push_back(static_cast<char>(c));
        }
    }
    while (!safe_title.empty() && (safe_title.back() == ' ' || safe_title.back() == '.')) safe_title.pop_back();
    if (safe_title.empty()) safe_title = book_.book_id.empty() ? "weread_notes" : book_.book_id;
    if (safe_title.size() > 90) {
        size_t cut = 90;
        while (cut > 0 && (static_cast<unsigned char>(safe_title[cut]) & 0xC0) == 0x80) --cut;
        safe_title.resize(cut);
    }
    std::string filename = safe_title + "_笔记.pdf";
    std::string full_path = out_dir + "/" + filename;
    std::string tmp_path = full_path + ".tmp";
    bool existed_before = (::stat(full_path.c_str(), &st) == 0);

    const int W = display_.width();
    const int H = display_.height();
    const int mx = std::clamp(cfg_.margin_x, 40, W / 6);
    const int top_y = std::max(72, cfg_.margin_top + 16);
    const int bot_y = H - std::max(76, cfg_.margin_bottom + 12);
    const int body_px = std::clamp(cfg_.font_size, 24, 56);
    const int body_lh = std::max(body_px + 8, static_cast<int>(body_px * cfg_.line_spacing));
    const int thought_px = body_px;
    const int thought_lh = body_lh;
    const int title_px = std::min(64, body_px + 12);
    const int content_w = std::max(200, W - mx * 2);

    enum class ItemKind { Title, SubTitle, ThickRule, Chapter, QuoteLine, ThoughtLine, Meta, Divider, Spacer };
    struct PdfItem {
        ItemKind kind = ItemKind::Spacer;
        std::string text;
        int font_px = 0;
        int height = 0;
        bool bold = false;
    };

    auto wrap_para = [&](const std::string& raw, int px, int max_w, bool bold) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (raw.empty()) return out;
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t ls = pos;
            int cw = 0;
            while (pos < raw.size()) {
                size_t prev = pos;
                uint32_t cp = utf8_next(raw, pos);
                if (cp == 0) break;
                if (cp == '\n') {
                    pos = prev;
                    break;
                }
                if (cp == '\r') continue;
                int adv = font_.get_glyph(cp, px, bold).advance_x;
                if (cw + adv > max_w && prev > ls) {
                    pos = prev;
                    break;
                }
                cw += adv;
            }
            out.push_back(raw.substr(ls, pos - ls));
            if (pos < raw.size() && raw[pos] == '\n') ++pos;
        }
        return out;
    };

    std::vector<PdfItem> items;
    for (const auto& tl : wrap_para(book_.title, title_px, content_w, true)) {
        items.push_back({ItemKind::Title, tl, title_px, title_px + 16, true});
    }
    std::string sub;
    if (!book_.author.empty()) sub = book_.author + "  ·  ";
    sub += "共 " + std::to_string(notes_.size()) + " 条笔记  ·  微信读书导出";
    items.push_back({ItemKind::SubTitle, sub, std::max(22, body_px - 10), std::max(34, body_px), false});
    items.push_back({ItemKind::ThickRule, "", 0, 26, false});

    std::string last_ch;
    for (size_t i = 0; i < notes_.size(); ++i) {
        const auto& n = notes_[i];
        if (!n.chapter_title.empty() && n.chapter_title != last_ch) {
            if (!last_ch.empty()) items.push_back({ItemKind::Spacer, "", 0, 18, false});
            last_ch = n.chapter_title;
            int ch_px = std::min(body_px + 2, 52);
            for (const auto& cl : wrap_para(n.chapter_title, ch_px, content_w, true)) {
                items.push_back({ItemKind::Chapter, cl, ch_px, ch_px + 18, true});
            }
            items.push_back({ItemKind::Spacer, "", 0, 8, false});
        }

        if (!n.mark_text.empty()) {
            for (const auto& ql : wrap_para(n.mark_text, body_px, content_w - 22, false)) {
                items.push_back({ItemKind::QuoteLine, ql, body_px, body_lh, false});
            }
        }
        if (!n.thought.empty()) {
            items.push_back({ItemKind::Spacer, "", 0, 6, false});
            std::string th_str = "想法：" + n.thought;
            for (const auto& tl : wrap_para(th_str, thought_px, content_w - 22, true)) {
                items.push_back({ItemKind::ThoughtLine, tl, thought_px, thought_lh, true});
            }
        }
        if (n.create_time > 0) {
            std::time_t tt = static_cast<std::time_t>(n.create_time);
            std::tm tmb{};
            localtime_r(&tt, &tmb);
            char dbuf[32];
            std::strftime(dbuf, sizeof(dbuf), "%Y-%m-%d %H:%M", &tmb);
            items.push_back({ItemKind::Meta, std::string(dbuf), 22, 34, false});
        }
        if (i + 1 < notes_.size()) {
            items.push_back({ItemKind::Divider, "", 0, 24, false});
        }
    }

    // Slice items into pages (preventing orphaned Chapter headings at page bottom)
    std::vector<std::pair<size_t, size_t>> page_ranges;
    size_t idx = 0;
    while (idx < items.size()) {
        while (idx < items.size() &&
               (items[idx].kind == ItemKind::Spacer || items[idx].kind == ItemKind::Divider)) {
            ++idx;
        }
        if (idx >= items.size()) break;
        size_t p_start = idx;
        int y = top_y;
        while (idx < items.size()) {
            int ih = items[idx].height;
            if (y + ih > bot_y && idx > p_start) break;
            y += ih;
            ++idx;
        }
        while (idx > p_start + 1 &&
               (items[idx - 1].kind == ItemKind::Chapter || items[idx - 1].kind == ItemKind::Spacer)) {
            --idx;
        }
        page_ranges.push_back({p_start, idx});
    }

    if (page_ranges.empty()) {
        notes_status_ = "导出失败：无有效内容";
        return false;
    }

    PdfWriter pdf;
    if (!pdf.begin(tmp_path, 300)) {
        notes_status_ = "导出失败：无法写入 " + full_path;
        return false;
    }

    Canvas page_canvas(W, H);
    const int total_pages = static_cast<int>(page_ranges.size());
    for (int pi = 0; pi < total_pages; ++pi) {
        page_canvas.clear(255);

        if (pi > 0) {
            font_.draw_text_clipped(page_canvas, mx, 48, content_w, book_.title + " · 读书笔记", 22, 110);
            page_canvas.draw_hline(mx, 60, content_w, 220);
        }

        int y = top_y;
        auto [ps, pe] = page_ranges[static_cast<size_t>(pi)];
        for (size_t k = ps; k < pe; ++k) {
            const auto& it = items[k];
            switch (it.kind) {
                case ItemKind::Title:
                    font_.draw_text(page_canvas, mx, y + it.font_px, it.text, it.font_px, 0, true);
                    break;
                case ItemKind::SubTitle:
                    font_.draw_text(page_canvas, mx, y + it.font_px, it.text, it.font_px, 80, false);
                    break;
                case ItemKind::ThickRule:
                    page_canvas.fill_rect(mx, y + 8, content_w, 3, 0);
                    break;
                case ItemKind::Chapter:
                    font_.draw_text(page_canvas, mx, y + it.font_px, it.text, it.font_px, 0, true);
                    break;
                case ItemKind::QuoteLine:
                    page_canvas.fill_rect(mx, y + 4, 5, it.height - 2, 110);
                    font_.draw_text(page_canvas, mx + 20, y + it.font_px, it.text, it.font_px, 0, false);
                    break;
                case ItemKind::ThoughtLine:
                    font_.draw_text(page_canvas, mx + 20, y + it.font_px, it.text, it.font_px, 0, true);
                    break;
                case ItemKind::Meta:
                    font_.draw_text(page_canvas, mx + 20, y + it.font_px, it.text, it.font_px, 120, false);
                    break;
                case ItemKind::Divider:
                    page_canvas.draw_hline(mx, y + it.height / 2, content_w, 215);
                    break;
                case ItemKind::Spacer:
                    break;
            }
            y += it.height;
        }

        std::string pg_str = "第 " + std::to_string(pi + 1) + " / " + std::to_string(total_pages) + " 页";
        int pw = font_.measure_width(pg_str, 22);
        font_.draw_text(page_canvas, (W - pw) / 2, H - 30, pg_str, 22, 100);

        if (!pdf.add_page(page_canvas)) {
            std::remove(tmp_path.c_str());
            notes_status_ = "导出失败：PDF 页面编码异常";
            return false;
        }
    }

    if (!pdf.finish()) {
        std::remove(tmp_path.c_str());
        notes_status_ = "导出失败：PDF 写入未完成";
        return false;
    }

    // Atomically overwrite any previous PDF of the same book (safe on FAT32 too)
    std::remove(full_path.c_str());
    if (std::rename(tmp_path.c_str(), full_path.c_str()) != 0) {
        std::remove(tmp_path.c_str());
        notes_status_ = "导出失败：无法覆盖目标文件";
        return false;
    }

    notes_status_ = std::string(existed_before ? "已覆盖更新 " : "已导出 ") +
                    std::to_string(total_pages) + " 页 → " + short_dir + "/" + filename;
    toast_msg_ = existed_before ? ("笔记 PDF 已覆盖更新到 " + short_dir) : ("笔记 PDF 已导出到 " + short_dir);
    log_info("ReaderView", "Exported notes PDF (" + std::to_string(total_pages) + " pages): " + full_path);
    return true;
}

void ReaderView::build_page_char_boxes() {
    if (pages_.empty() || cur_page_ < 0 || cur_page_ >= static_cast<int>(pages_.size())) {
        page_chars_.clear();
        page_plain_text_.clear();
        return;
    }
    if (page_chars_chapter_ == cur_chapter_pos_ && page_chars_page_ == cur_page_ && !page_chars_.empty()) {
        return;
    }
    page_chars_.clear();
    page_plain_text_.clear();
    page_chars_chapter_ = cur_chapter_pos_;
    page_chars_page_ = cur_page_;

    const PageLayout& pg = pages_[static_cast<size_t>(cur_page_)];
    for (int li = 0; li < static_cast<int>(pg.lines.size()); ++li) {
        const auto& ln = pg.lines[static_cast<size_t>(li)];
        int pen_x = ln.x_offset;
        bool cur_bold = ln.is_heading;
        size_t pos = 0;
        while (pos < ln.text.size()) {
            size_t prev = pos;
            uint32_t cp = utf8_next(ln.text, pos);
            if (cp == 0) break;
            if (cp == kStyleBoldOn)  { cur_bold = true; continue; }
            if (cp == kStyleBoldOff) { cur_bold = false; continue; }
            int adv = font_.get_glyph(cp, ln.font_size, cur_bold).advance_x;
            PageCharBox box;
            box.line_idx = li;
            box.x0 = pen_x;
            box.x1 = pen_x + std::max(4, adv);
            box.y_top = ln.y_baseline - ln.font_size;
            box.y_base = ln.y_baseline;
            box.byte_pos = page_plain_text_.size();
            box.byte_len = pos - prev;
            page_plain_text_.append(ln.text, prev, pos - prev);
            page_chars_.push_back(box);
            pen_x += adv;
        }
    }
}

int ReaderView::hit_test_char(int x, int y) const {
    if (page_chars_.empty()) return -1;
    int best = -1;
    int best_dist = 100000000;
    for (int i = 0; i < static_cast<int>(page_chars_.size()); ++i) {
        const auto& b = page_chars_[static_cast<size_t>(i)];
        int cy = (b.y_top + b.y_base) / 2;
        int cx = (b.x0 + b.x1) / 2;
        int dy = std::abs(y - cy);
        int dx = std::abs(x - cx);
        // Weight vertical distance strongly so dragging snaps cleanly to the line under the finger
        int dist = dy * 4 + dx;
        if (dist < best_dist) {
            best_dist = dist;
            best = i;
        }
    }
    return best;
}

std::string ReaderView::selected_plain_text(int& out_start_byte, int& out_end_byte) const {
    out_start_byte = 0;
    out_end_byte = 0;
    if (page_chars_.empty() || sel_anchor_ < 0 || sel_end_ < 0) return "";
    int lo = std::clamp(std::min(sel_anchor_, sel_end_), 0, static_cast<int>(page_chars_.size()) - 1);
    int hi = std::clamp(std::max(sel_anchor_, sel_end_), 0, static_cast<int>(page_chars_.size()) - 1);
    size_t sb = page_chars_[static_cast<size_t>(lo)].byte_pos;
    size_t eb = page_chars_[static_cast<size_t>(hi)].byte_pos + page_chars_[static_cast<size_t>(hi)].byte_len;
    if (eb > page_plain_text_.size() || eb <= sb) return "";
    out_start_byte = static_cast<int>(sb);
    out_end_byte = static_cast<int>(eb);
    return page_plain_text_.substr(sb, eb - sb);
}

int ReaderView::find_overlapping_note_idx() const {
    if (cur_chapter_pos_ < 0 || cur_chapter_pos_ >= static_cast<int>(chapters_.size())) return -1;
    int cur_uid = chapters_[static_cast<size_t>(cur_chapter_pos_)].chapter_uid;
    int sb = 0, eb = 0;
    std::string sel = selected_plain_text(sb, eb);
    if (sel.empty()) return -1;
    for (int i = 0; i < static_cast<int>(notes_.size()); ++i) {
        const auto& n = notes_[static_cast<size_t>(i)];
        if (n.chapter_uid != cur_uid || n.mark_text.empty()) continue;
        if (n.mark_text.find(sel) != std::string::npos || sel.find(n.mark_text) != std::string::npos) {
            return i;
        }
    }
    return -1;
}

void ReaderView::draw_page_highlights_and_selection(Canvas& canvas, bool for_drag_only) {
    if (page_chars_.empty()) return;
    if (!for_drag_only) page_note_boxes_.clear();

    auto draw_span = [&](size_t byte_start, size_t byte_end, bool is_selection, int note_idx, bool has_thought) {
        int cur_line = -1;
        int run_x0 = 0, run_x1 = 0, run_y_top = 0, run_y_base = 0;
        auto flush_run = [&]() {
            if (cur_line < 0 || run_x1 <= run_x0) return;
            if (is_selection) {
                if (!for_drag_only) {
                    canvas.fill_rect(run_x0, run_y_top - 4, run_x1 - run_x0, run_y_base - run_y_top + 12, 222);
                }
                canvas.fill_rect(run_x0, run_y_base + 5, run_x1 - run_x0, 5, 0);
            } else {
                // Crisp WeRead-style underline; double underline when a thought is attached!
                if (has_thought) {
                    canvas.fill_rect(run_x0, run_y_base + 5, run_x1 - run_x0, 3, 0);
                    canvas.fill_rect(run_x0, run_y_base + 11, run_x1 - run_x0, 2, 60);
                } else {
                    canvas.fill_rect(run_x0, run_y_base + 7, run_x1 - run_x0, 3, 35);
                }
                if (!for_drag_only && note_idx >= 0) {
                    page_note_boxes_.push_back(PageNoteBox{note_idx, run_x0, run_y_top - 4, run_x1, run_y_base + 12});
                }
            }
            cur_line = -1;
        };
        for (const auto& b : page_chars_) {
            if (b.byte_pos + b.byte_len <= byte_start || b.byte_pos >= byte_end) continue;
            if (b.line_idx != cur_line) {
                flush_run();
                cur_line = b.line_idx;
                run_x0 = b.x0;
                run_x1 = b.x1;
                run_y_top = b.y_top;
                run_y_base = b.y_base;
            } else {
                run_x1 = b.x1;
            }
        }
        flush_run();
    };

    // 1. Saved highlights for current chapter
    if (cur_chapter_pos_ >= 0 && cur_chapter_pos_ < static_cast<int>(chapters_.size())) {
        int cur_uid = chapters_[static_cast<size_t>(cur_chapter_pos_)].chapter_uid;
        for (int ni = 0; ni < static_cast<int>(notes_.size()); ++ni) {
            const auto& n = notes_[static_cast<size_t>(ni)];
            if (n.chapter_uid != cur_uid || n.mark_text.size() < 3) continue;
            bool has_th = !n.thought.empty();
            size_t found = page_plain_text_.find(n.mark_text);
            if (found != std::string::npos) {
                draw_span(found, found + n.mark_text.size(), false, ni, has_th);
            } else {
                // Also match prefix/suffix if highlight spans across page boundary
                size_t probe_len = std::min<size_t>(n.mark_text.size(), 24);
                while (probe_len < n.mark_text.size() &&
                       (static_cast<unsigned char>(n.mark_text[probe_len]) & 0xC0) == 0x80) ++probe_len;
                size_t pf = page_plain_text_.find(n.mark_text.substr(0, probe_len));
                if (pf != std::string::npos) {
                    draw_span(pf, std::min(page_plain_text_.size(), pf + n.mark_text.size()), false, ni, has_th);
                }
            }
        }
    }

    // 2. Active drag/menu selection is rendered post-text via invert_active_selection() (crisp black-bg white-text!)

    // 3. In-book search keyword highlight (so eyes immediately lock onto matched term!)
    if (!for_drag_only && !bs_highlight_query_.empty() && bs_highlight_query_.size() <= page_plain_text_.size()) {
        size_t pos = 0;
        while ((pos = page_plain_text_.find(bs_highlight_query_, pos)) != std::string::npos) {
            draw_span(pos, pos + bs_highlight_query_.size(), true, -1, false);
            pos += bs_highlight_query_.size();
        }
    }
}

void ReaderView::invert_active_selection(Canvas& canvas) const {
    if (!sel_active_ || sel_anchor_ < 0 || sel_end_ < 0 || page_chars_.empty()) return;
    int sb = 0, eb = 0;
    if (selected_plain_text(sb, eb).empty()) return;
    size_t byte_start = static_cast<size_t>(sb);
    size_t byte_end = static_cast<size_t>(eb);

    int cur_line = -1;
    int run_x0 = 0, run_x1 = 0, run_y_top = 0, run_y_base = 0;
    auto flush_run = [&]() {
        if (cur_line < 0 || run_x1 <= run_x0) return;
        invert_canvas_rect(canvas, run_x0, run_y_top - 4, run_x1 - run_x0, run_y_base - run_y_top + 12);
        cur_line = -1;
    };
    for (const auto& b : page_chars_) {
        if (b.byte_pos + b.byte_len <= byte_start || b.byte_pos >= byte_end) continue;
        if (b.line_idx != cur_line) {
            flush_run();
            cur_line = b.line_idx;
            run_x0 = b.x0;
            run_x1 = b.x1;
            run_y_top = b.y_top;
            run_y_base = b.y_base;
        } else {
            run_x1 = b.x1;
        }
    }
    flush_run();
}

void ReaderView::draw_selection_handles(Canvas& canvas) const {
    if (!sel_active_ || sel_anchor_ < 0 || sel_end_ < 0 || page_chars_.empty()) return;
    int n = static_cast<int>(page_chars_.size());
    int lo = std::clamp(std::min(sel_anchor_, sel_end_), 0, n - 1);
    int hi = std::clamp(std::max(sel_anchor_, sel_end_), 0, n - 1);
    const auto& b0 = page_chars_[static_cast<size_t>(lo)];
    const auto& b1 = page_chars_[static_cast<size_t>(hi)];

    auto draw_dot = [&](int cx, int cy, int r) {
        const int r_halo = r + 2;
        for (int dy = -r_halo; dy <= r_halo; ++dy) {
            for (int dx = -r_halo; dx <= r_halo; ++dx) {
                int d2 = dx * dx + dy * dy;
                if (d2 <= r * r) canvas.set_pixel(cx + dx, cy + dy, 0);
                else if (d2 <= r_halo * r_halo) canvas.set_pixel(cx + dx, cy + dy, 255);
            }
        }
    };

    // Start handle: left vertical bar + top-left lollipop knob (never collides with end handle even on 1 char!)
    int sx = b0.x0;
    int sy_top = b0.y_top - 4;
    int sy_bot = b0.y_base + 8;
    canvas.fill_rect(sx - 2, sy_top - 12, 4, (sy_bot - sy_top) + 12, 0);
    draw_dot(sx, sy_top - 14, 11);

    // End handle: right vertical bar + bottom-right lollipop knob
    int ex = b1.x1;
    int ey_top = b1.y_top - 4;
    int ey_bot = b1.y_base + 8;
    canvas.fill_rect(ex - 2, ey_top, 4, (ey_bot - ey_top) + 12, 0);
    draw_dot(ex, ey_bot + 14, 11);
}

void ReaderView::render_note_detail_panel(Canvas& canvas) {
    if (active_note_idx_ < 0 || active_note_idx_ >= static_cast<int>(notes_.size())) return;
    const auto& n = notes_[static_cast<size_t>(active_note_idx_)];
    const int W = canvas.width();
    const int H = canvas.height();
    int cw = W - 96;
    int ch = std::min(H - 200, 740);
    int cx = (W - cw) / 2;
    int cy = (H - ch) / 2;

    // Drop shadow + crisp white card
    canvas.fill_rect(cx + 8, cy + 8, cw, ch, 140);
    canvas.fill_rect(cx, cy, cw, ch, 255);
    canvas.stroke_rect(cx, cy, cw, ch, 3, 0);

    // Header: 我的想法 / 我的划线 + date
    std::string title = n.thought.empty() ? "我的划线" : "我的想法";
    font_.draw_text(canvas, cx + 32, cy + 56, title, 34, 0, true);
    if (n.create_time > 0) {
        std::time_t tt = static_cast<std::time_t>(n.create_time);
        std::tm tmb{};
        localtime_r(&tt, &tmb);
        char dbuf[24];
        std::strftime(dbuf, sizeof(dbuf), "%Y-%m-%d %H:%M", &tmb);
        std::string ds(dbuf);
        int dw = font_.measure_width(ds, 24);
        font_.draw_text(canvas, cx + cw - 32 - dw, cy + 52, ds, 24, 90);
    }
    canvas.draw_hline(cx + 28, cy + 78, cw - 56, 180);

    auto draw_wrapped = [&](int x, int y_start, int max_w, const std::string& text,
                            int px, int line_h, uint8_t color, bool bold, int max_lines) -> int {
        int y = y_start;
        size_t pos = 0;
        for (int ln = 0; ln < max_lines && pos < text.size(); ++ln) {
            size_t line_start = pos;
            int cur_w = 0;
            while (pos < text.size()) {
                size_t prev = pos;
                uint32_t cp = utf8_next(text, pos);
                if (cp == 0) break;
                if (cp == '\n') break;
                if (cp == '\r') continue;
                int adv = font_.get_glyph(cp, px, bold).advance_x;
                if (cur_w + adv > max_w && prev > line_start) { pos = prev; break; }
                cur_w += adv;
            }
            std::string seg = text.substr(line_start, pos - line_start);
            while (!seg.empty() && (seg.back() == '\n' || seg.back() == '\r')) seg.pop_back();
            if (ln == max_lines - 1 && pos < text.size()) {
                font_.draw_text_clipped(canvas, x, y, max_w, seg + "…", px, color, bold);
            } else {
                font_.draw_text(canvas, x, y, seg, px, color, bold);
            }
            y += line_h;
        }
        return y;
    };

    int bar_y = cy + ch - 92;
    int y = cy + 124;
    if (!n.mark_text.empty()) {
        int q_top = y - 28;
        int y_after = draw_wrapped(cx + 52, y, cw - 88, n.mark_text, 28, 42, 60, false,
                                   n.thought.empty() ? 8 : 4);
        canvas.fill_rect(cx + 32, q_top, 6, std::max(36, y_after - q_top - 10), 110);
        y = y_after + 18;
    }

    if (!n.thought.empty()) {
        canvas.draw_hline(cx + 32, y - 16, cw - 64, 210);
        y += 22;
        int avail_lines = std::max(4, (bar_y - 16 - y) / 48);
        draw_wrapped(cx + 32, y, cw - 64, n.thought, 32, 48, 0, true, avail_lines);
    }

    // Bottom action bar
    canvas.draw_hline(cx, bar_y, cw, 0);
    bool can_delete = !n.bookmark_id.empty();
    int cols = can_delete ? 3 : 2;
    int bw = cw / cols;
    std::string del_lbl = n.thought.empty() ? "删除划线" : "删除想法";
    std::string labels[3] = {
        n.thought.empty() ? "写想法" : "追加想法",
        can_delete ? del_lbl : "关闭",
        "关闭"
    };
    for (int i = 0; i < cols; ++i) {
        if (i > 0) canvas.fill_rect(cx + i * bw, bar_y + 16, 2, 60, 180);
        int lw = font_.measure_width(labels[i], 30);
        font_.draw_text(canvas, cx + i * bw + (bw - lw) / 2, bar_y + 56, labels[i], 30, 0, i == 0);
    }
}

Rect ReaderView::selection_menu_rect() const {
    const int W = display_.width();
    const int H = display_.height();
    const int mw = std::min(W - 60, 740);
    const int mh = 152; // Top 62px fine-tune strip + bottom 90px 4-action bar
    int mx = (W - mw) / 2;
    int my = H / 2 - mh / 2;
    if (!page_chars_.empty() && sel_anchor_ >= 0 && sel_end_ >= 0) {
        int lo = std::clamp(std::min(sel_anchor_, sel_end_), 0, static_cast<int>(page_chars_.size()) - 1);
        int hi = std::clamp(std::max(sel_anchor_, sel_end_), 0, static_cast<int>(page_chars_.size()) - 1);
        int top_y = page_chars_[static_cast<size_t>(lo)].y_top;
        int bot_y = page_chars_[static_cast<size_t>(hi)].y_base + 18;
        if (top_y - mh - 24 >= 88) my = top_y - mh - 24;
        else if (bot_y + mh + 24 <= H - 80) my = bot_y + 24;
        else my = H - mh - 96;
    }
    return {mx, my, mw, mh};
}

void ReaderView::draw_selection_menu(Canvas& canvas) {
    Rect r = selection_menu_rect();
    const int tune_h = 62;
    const int act_y = r.y + tune_h;
    const int act_h = r.h - tune_h;

    canvas.fill_rect(r.x + 6, r.y + 6, r.w, r.h, 160); // Crisp E-Ink drop shadow

    // Top row: per-character selection fine-tuning strip [ 起点 ◀ ] [ 起点 ▶ ] [ 终点 ◀ ] [ 终点 ▶ ]
    canvas.fill_rect(r.x, r.y, r.w, tune_h, 242);
    canvas.stroke_rect(r.x, r.y, r.w, tune_h, 2, 0);
    const char* tune_labels[4] = {"起点 ◀", "起点 ▶", "终点 ◀", "终点 ▶"};
    int col_w = r.w / 4;
    for (int i = 0; i < 4; ++i) {
        if (i > 0) canvas.fill_rect(r.x + i * col_w, r.y + 12, 2, tune_h - 24, 180);
        int tw = font_.measure_width(tune_labels[i], 23);
        font_.draw_text(canvas, r.x + i * col_w + (col_w - tw) / 2, r.y + 41, tune_labels[i], 23, 20);
    }

    // Bottom row: clean white-background 4-button action bar (black text + crisp black border)
    canvas.fill_rect(r.x, act_y, r.w, act_h, 255);
    canvas.stroke_rect(r.x, act_y, r.w, act_h, 2, 0);
    bool has_overlap = (find_overlapping_note_idx() >= 0);
    const char* labels[4] = {has_overlap ? "删除划线" : "划线", "写想法", "查词", "搜本书"};
    for (int i = 0; i < 4; ++i) {
        if (i > 0) canvas.fill_rect(r.x + i * col_w, act_y + 18, 2, act_h - 36, 180);
        int tw = font_.measure_width(labels[i], 28, i == 0);
        font_.draw_text(canvas, r.x + i * col_w + (col_w - tw) / 2, act_y + 56, labels[i], 28, 0, i == 0);
    }
}

void ReaderView::open_write_thought(const std::string& quote, int ch_start, int ch_end) {
    if (!pinyin_.ready()) pinyin_.init(cfg_.data_dir);
    th_quote_ = quote;
    th_text_.clear();
    th_kb_.reset(false);
    th_fast_kb_dirty_ = false;
    th_start_off_ = ch_start;
    th_end_off_ = ch_end;
    panel_ = PanelMode::WriteThought;
    dirty_ = true;
}

void ReaderView::submit_thought() {
    th_kb_.flush_composing(th_text_);
    th_fast_kb_dirty_ = false;
    if (th_text_.empty()) {
        toast_msg_ = "请输入想法内容";
        panel_ = PanelMode::None;
        turns_since_full_ = cfg_.full_refresh_every;
        dirty_ = true;
        return;
    }

    if (cur_chapter_pos_ >= 0 && cur_chapter_pos_ < static_cast<int>(chapters_.size())) {
        const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
        std::string new_rid, err;
        bool synced = api_.add_review(book_.book_id, ch.chapter_uid, book_.version,
                                      th_start_off_, th_end_off_, th_quote_, th_text_, new_rid, &err);
        BookNoteItem ni;
        ni.bookmark_id = new_rid;
        ni.chapter_uid = ch.chapter_uid;
        ni.chapter_title = ch.title;
        ni.mark_text = th_quote_;
        ni.thought = th_text_;
        ni.range_start = th_start_off_;
        ni.create_time = static_cast<int64_t>(std::time(nullptr));
        notes_.push_back(std::move(ni));
        sort_book_notes();
        api_.save_book_notes(book_.book_id, notes_);
        toast_msg_ = synced ? "想法已发布并同步" : "想法已本地保存";
    }
    panel_ = PanelMode::None;
    turns_since_full_ = cfg_.full_refresh_every;
    dirty_ = true;
}

void ReaderView::handle_thought_keyboard_tap(int x, int y) {
    KbEvent ke = th_kb_.handle_tap(x, y, display_.width(), display_.height(), th_text_);
    if (ke == KbEvent::ComposingChanged || ke == KbEvent::TextChanged) {
        dirty_ = true;
        th_fast_kb_dirty_ = true;
    } else if (ke == KbEvent::ModeChanged) {
        dirty_ = true;
        th_fast_kb_dirty_ = false;
    } else if (ke == KbEvent::Submit) {
        submit_thought();
    }
}

void ReaderView::render_write_thought(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int kb_top = H - PinyinKeyboard::kHeight;
    canvas.clear(255);

    // Top bar: [‹ 取消]   写想法   [发布]
    font_.draw_text(canvas, 40, 74, "‹ 取消", 36, 0);
    std::string hdr = "写想法";
    int hw = font_.measure_width(hdr, 36);
    font_.draw_text(canvas, (W - hw) / 2, 74, hdr, 36, 0, true);
    int btn_w = 146, btn_x = W - 40 - btn_w;
    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int pw = font_.measure_width("发布", 34);
    font_.draw_text(canvas, btn_x + (btn_w - pw) / 2, 72, "发布", 34, 255, true);
    canvas.fill_rect(0, 114, W, 3, 0);

    // Quoted passage box
    int y = 140;
    canvas.fill_rect(48, y, 6, 110, 110);
    int qmax = W - 116;
    size_t qpos = 0;
    for (int line_i = 0; line_i < 2 && qpos < th_quote_.size(); ++line_i) {
        size_t ls = qpos;
        int cw = 0;
        while (qpos < th_quote_.size()) {
            size_t prev = qpos;
            uint32_t cp = utf8_next(th_quote_, qpos);
            if (cp == 0) break;
            int adv = font_.get_glyph(cp, 28).advance_x;
            if (cw + adv > qmax && prev > ls) { qpos = prev; break; }
            cw += adv;
        }
        font_.draw_text_clipped(canvas, 70, y + 36 + line_i * 44, qmax, th_quote_.substr(ls, qpos - ls), 28, 60);
    }
    y += 136;
    canvas.draw_hline(48, y, W - 96, 190);
    y += 28;

    // Thought text input area
    std::string body = th_text_;
    if (th_kb_.has_composing()) {
        const std::string& py = th_kb_.segmented_pinyin().empty() ? th_kb_.raw_pinyin() : th_kb_.segmented_pinyin();
        body += (body.empty() ? "" : " ") + py;
    }
    int box_h = std::max(140, kb_top - y - 24);
    canvas.stroke_rect(48, y, W - 96, box_h, 2, 40);
    if (body.empty()) {
        font_.draw_text(canvas, 68, y + 54, "写下你的想法...", 34, 110);
    } else {
        std::string show = body + "|";
        int tmax = W - 136;
        size_t pos = 0;
        int ty = y + 52;
        while (pos < show.size() && ty < y + box_h - 16) {
            size_t ls = pos;
            int cw = 0;
            while (pos < show.size()) {
                size_t prev = pos;
                uint32_t cp = utf8_next(show, pos);
                if (cp == 0) break;
                int adv = font_.get_glyph(cp, 34).advance_x;
                if (cw + adv > tmax && prev > ls) { pos = prev; break; }
                cw += adv;
            }
            font_.draw_text(canvas, 68, ty, show.substr(ls, pos - ls), 34, 0);
            ty += 50;
        }
    }

    th_kb_.render(canvas);
}

void ReaderView::render_book_search(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int kb_top = H - PinyinKeyboard::kHeight;
    canvas.clear(255);

    // Top search bar
    font_.draw_text(canvas, 40, 74, "‹ 返回", 36, 0);
    int btn_w = 146;
    int btn_x = W - 40 - btn_w;
    int box_w = btn_x - 200 - 18;
    canvas.stroke_rect(200, 22, box_w, 72, 2, 0);
    std::string display_q = bs_query_;
    if (bs_kb_.has_composing()) {
        const std::string& py = bs_kb_.segmented_pinyin().empty() ? bs_kb_.raw_pinyin() : bs_kb_.segmented_pinyin();
        display_q += (display_q.empty() ? "" : " ") + py;
    }
    if (display_q.empty()) {
        font_.draw_text_clipped(canvas, 220, 70, box_w - 40, "在《" + book_.title + "》中搜索...", 28, 95);
    } else {
        font_.draw_text_clipped(canvas, 220, 72, box_w - 40, display_q + "|", 34, 0);
    }

    canvas.fill_rect(btn_x, 22, btn_w, 72, 0);
    int sw = font_.measure_width("搜索", 34);
    font_.draw_text(canvas, btn_x + (btn_w - sw) / 2, 72, "搜索", 34, 255);
    canvas.fill_rect(0, 114, W, 3, 0);

    const bool show_hist_bar = bs_kb_visible_ && !bs_history_.empty();
    const int hist_top = kb_top - 64;
    const int list_bottom = show_hist_bar ? hist_top : (bs_kb_visible_ ? kb_top : H - 118);
    int per_page = std::max(2, (list_bottom - 126) / 148);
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

    // Recent search history quick-chip bar right above keyboard
    bs_history_chips_.clear();
    if (show_hist_bar) {
        canvas.fill_rect(0, hist_top, W, 64, 248);
        canvas.draw_hline(0, hist_top, W, 190);
        font_.draw_text(canvas, 28, hist_top + 41, "历史", 22, 100);
        int cx = 86;
        const int max_x = W - 120;
        for (const auto& q : bs_history_) {
            int tw = std::min(220, font_.measure_width(q, 23));
            int cw = tw + 28;
            if (cx + cw > max_x) break;
            canvas.fill_rect(cx, hist_top + 11, cw, 42, 255);
            canvas.stroke_rect(cx, hist_top + 11, cw, 42, 1, 90);
            font_.draw_text_clipped(canvas, cx + 14, hist_top + 40, cw - 24, q, 23, 20);
            bs_history_chips_.push_back({cx, hist_top + 11, cw, 42, q});
            cx += cw + 12;
        }
        int clr_w = font_.measure_width("清空", 22);
        font_.draw_text(canvas, W - 32 - clr_w, hist_top + 41, "清空", 22, 90);
    }

    if (bs_kb_visible_) {
        bs_kb_.render(canvas);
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

std::string ReaderView::bookmarks_file_path() const {
    if (book_.book_id.empty()) return "";
    return cfg_.cache_dir() + "/" + book_.book_id + "/bookmarks.json";
}

void ReaderView::load_bookmarks() {
    bookmarks_.clear();
    std::string p = bookmarks_file_path();
    if (p.empty()) return;
    std::ifstream ifs(p);
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_array()) return;
    for (const auto& item : j.as_array()) {
        if (!item.is_object()) continue;
        PageBookmarkItem bm;
        bm.bookmark_id = item["bookmark_id"].as_string();
        bm.chapter_uid = item["chapter_uid"].as_int(0);
        bm.char_offset = item["char_offset"].as_int(0);
        bm.chapter_title = item["chapter_title"].as_string();
        bm.snippet = item["snippet"].as_string();
        bm.created_at = item["created_at"].as_int64(0);
        if (bm.chapter_uid > 0) bookmarks_.push_back(std::move(bm));
    }
}

void ReaderView::save_bookmarks() const {
    std::string p = bookmarks_file_path();
    if (p.empty()) return;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    std::string dir = cfg_.cache_dir() + "/" + book_.book_id;
    mkdir(dir.c_str(), 0755);

    Json arr = Json::array();
    for (const auto& bm : bookmarks_) {
        Json o = Json::object();
        if (!bm.bookmark_id.empty()) o["bookmark_id"] = bm.bookmark_id;
        o["chapter_uid"] = bm.chapter_uid;
        o["char_offset"] = bm.char_offset;
        o["chapter_title"] = bm.chapter_title;
        o["snippet"] = bm.snippet;
        o["created_at"] = bm.created_at;
        arr.push_back(std::move(o));
    }
    std::ofstream ofs(p);
    if (ofs.is_open()) ofs << arr.dump(2) << "\n";
}

void ReaderView::sync_cloud_bookmarks(bool force) {
    if (book_.book_id.empty()) return;
    if (bookmarks_synced_ && !force) return;

    // 1. Push any local-only offline bookmarks up to WeRead cloud first
    for (auto& bm : bookmarks_) {
        if (!bm.bookmark_id.empty()) continue;
        int ch_idx = 0;
        for (const auto& c : chapters_) {
            if (c.chapter_uid == bm.chapter_uid) { ch_idx = c.chapter_idx; break; }
        }
        std::string new_id;
        if (api_.add_page_bookmark(book_.book_id, bm.chapter_uid, ch_idx, book_.version,
                                   bm.char_offset, bm.snippet, new_id) && !new_id.empty()) {
            bm.bookmark_id = new_id;
        }
    }

    // 2. Pull cloud page bookmarks (type=0) and merge cleanly with local offline entries
    std::vector<PageBookmarkItem> cloud;
    if (!api_.fetch_page_bookmarks(book_.book_id, chapters_, cloud)) {
        return;
    }
    bookmarks_synced_ = true;

    std::vector<PageBookmarkItem> merged = std::move(cloud);
    for (const auto& local_bm : bookmarks_) {
        // Keep only unsynced local-only bookmarks (synced deletions from other devices stay deleted!)
        if (!local_bm.bookmark_id.empty()) continue;
        bool dup = false;
        for (const auto& cm : merged) {
            if (cm.chapter_uid == local_bm.chapter_uid &&
                std::abs(cm.char_offset - local_bm.char_offset) < 16) {
                dup = true;
                break;
            }
        }
        if (!dup) merged.push_back(local_bm);
    }

    std::sort(merged.begin(), merged.end(), [](const PageBookmarkItem& a, const PageBookmarkItem& b) {
        return a.created_at > b.created_at;
    });
    bookmarks_ = std::move(merged);
    save_bookmarks();
}

int ReaderView::find_current_page_bookmark_idx() const {
    if (chapters_.empty() || cur_chapter_pos_ < 0 ||
        cur_chapter_pos_ >= static_cast<int>(chapters_.size()) ||
        pages_.empty() || cur_page_ < 0 || cur_page_ >= static_cast<int>(pages_.size())) {
        return -1;
    }
    int uid = chapters_[static_cast<size_t>(cur_chapter_pos_)].chapter_uid;
    const auto& pg = pages_[static_cast<size_t>(cur_page_)];
    for (size_t i = 0; i < bookmarks_.size(); ++i) {
        if (bookmarks_[i].chapter_uid != uid) continue;
        int off = bookmarks_[i].char_offset;
        int pg_start = static_cast<int>(pg.start_char_offset);
        int pg_end   = static_cast<int>(pg.end_char_offset);
        if (pg_end > pg_start) {
            if (off >= pg_start && off < pg_end) {
                return static_cast<int>(i);
            }
        } else if (off == pg_start) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void ReaderView::toggle_current_bookmark() {
    if (chapters_.empty() || cur_chapter_pos_ < 0 ||
        cur_chapter_pos_ >= static_cast<int>(chapters_.size()) ||
        pages_.empty() || cur_page_ < 0 || cur_page_ >= static_cast<int>(pages_.size())) {
        return;
    }
    int existing = find_current_page_bookmark_idx();
    if (existing >= 0) {
        std::string bid = bookmarks_[static_cast<size_t>(existing)].bookmark_id;
        bookmarks_.erase(bookmarks_.begin() + existing);
        save_bookmarks();
        bool cloud_ok = (!bid.empty() && api_.remove_bookmark(bid));
        toast_msg_ = cloud_ok ? "已取消书签(已同步)" : "已取消书签";
        return;
    }

    const auto& ch = chapters_[static_cast<size_t>(cur_chapter_pos_)];
    const auto& pg = pages_[static_cast<size_t>(cur_page_)];
    PageBookmarkItem bm;
    bm.chapter_uid = ch.chapter_uid;
    bm.char_offset = static_cast<int>(pg.start_char_offset);
    bm.chapter_title = ch.title;
    bm.created_at = static_cast<int64_t>(std::time(nullptr));

    // Extract clean snippet from first non-empty lines on the page
    std::string raw;
    for (const auto& ln : pg.lines) {
        for (char c : ln.text) {
            if (c != '\x01' && c != '\x02') raw.push_back(c);
        }
        if (raw.size() >= 120) break;
    }
    if (raw.empty() && !pg.images.empty()) raw = "[插图页]";
    bm.snippet = raw;

    std::string cloud_id;
    bool synced = api_.add_page_bookmark(book_.book_id, ch.chapter_uid, ch.chapter_idx, book_.version,
                                         bm.char_offset, bm.snippet, cloud_id);
    if (synced && !cloud_id.empty()) bm.bookmark_id = cloud_id;

    bookmarks_.insert(bookmarks_.begin(), std::move(bm));
    save_bookmarks();
    toast_msg_ = synced ? "已添加书签(已同步)" : "已添加书签(离线)";
}

void ReaderView::jump_to_bookmark(const PageBookmarkItem& bm) {
    int target_pos = -1;
    for (int i = 0; i < static_cast<int>(chapters_.size()); ++i) {
        if (chapters_[static_cast<size_t>(i)].chapter_uid == bm.chapter_uid) {
            target_pos = i;
            break;
        }
    }
    if (target_pos < 0) return;

    if (target_pos != cur_chapter_pos_ ||
        (cur_page_ < static_cast<int>(pages_.size()) &&
         (bm.char_offset < static_cast<int>(pages_[static_cast<size_t>(cur_page_)].start_char_offset) ||
          bm.char_offset >= static_cast<int>(pages_[static_cast<size_t>(cur_page_)].end_char_offset)))) {
        jump_back_chapter_ = cur_chapter_pos_;
        jump_back_page_ = cur_page_;
        has_jump_back_ = true;
    }

    panel_ = PanelMode::None;
    load_chapter(target_pos, false, bm.char_offset);
    update_sync_position();
    dirty_ = true;
}

void ReaderView::open_dict_lookup(const std::string& word) {
    // Trim surrounding whitespace
    size_t s = 0, e = word.size();
    while (s < e && std::isspace(static_cast<unsigned char>(word[s]))) ++s;
    while (e > s && std::isspace(static_cast<unsigned char>(word[e - 1]))) --e;
    dict_query_ = word.substr(s, e - s);
    dict_results_.clear();
    dict_tab_idx_ = 0;
    dict_page_ = 0;
    dict_wrapped_lines_.clear();

    if (!dict_query_.empty()) {
        dict_results_ = dict_.lookup(dict_query_, false);
    }
    rebuild_dict_lines();
    panel_ = PanelMode::DictPopup;
    dirty_ = true;
}

void ReaderView::rebuild_dict_lines() {
    dict_wrapped_lines_.clear();
    if (dict_results_.empty()) return;
    if (dict_tab_idx_ < 0 || dict_tab_idx_ >= static_cast<int>(dict_results_.size())) {
        dict_tab_idx_ = 0;
    }

    const auto& res = dict_results_[static_cast<size_t>(dict_tab_idx_)];
    const int max_w = std::max(200, display_.width() - 96);
    const int font_sz = 28;

    std::string cur;
    int cur_w = 0;
    bool prev_empty = false;

    auto flush_line = [&](bool allow_empty) {
        if (cur.empty()) {
            if (allow_empty && !prev_empty && !dict_wrapped_lines_.empty()) {
                dict_wrapped_lines_.push_back("");
                prev_empty = true;
            }
        } else {
            dict_wrapped_lines_.push_back(cur);
            cur.clear();
            cur_w = 0;
            prev_empty = false;
        }
    };

    size_t pos = 0;
    while (pos < res.definition.size()) {
        size_t prev = pos;
        uint32_t cp = utf8_next(res.definition, pos);
        if (cp == 0) break;
        if (cp == '\r') continue;
        if (cp == '\n') {
            flush_line(true);
            continue;
        }
        int adv = font_.get_glyph(cp, font_sz).advance_x;
        if (cur_w + adv > max_w && !cur.empty()) {
            flush_line(false);
        }
        cur.append(res.definition, prev, pos - prev);
        cur_w += adv;
    }
    flush_line(false);
}

void ReaderView::render_dict_popup(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - 640;
    const int lines_per_page = 9;

    // White half-screen card anchored at bottom so top reading context stays visible
    canvas.fill_rect(0, top, W, 640, 255);
    canvas.fill_rect(0, top, W, 3, 0);

    // Header bar (top .. top + 84): word title + [搜本书] + [关闭]
    std::string title = dict_query_;
    if (!dict_results_.empty() && dict_tab_idx_ >= 0 &&
        dict_tab_idx_ < static_cast<int>(dict_results_.size())) {
        const auto& r = dict_results_[static_cast<size_t>(dict_tab_idx_)];
        if (!r.headword.empty() && r.headword != dict_query_) {
            title += "  (" + r.headword + ")";
        }
    }
    font_.draw_text_clipped(canvas, 48, top + 54, W - 432, title, 34, 0, true);

    // [词典] button (x = W - 368, w = 96)
    int dx = W - 368;
    canvas.stroke_rect(dx, top + 16, 96, 52, 2, 60);
    int dw = font_.measure_width("词典", 24);
    font_.draw_text(canvas, dx + (96 - dw) / 2, top + 51, "词典", 24, 20);

    // [搜本书] button (x = W - 256, w = 116)
    int sx = W - 256;
    canvas.stroke_rect(sx, top + 16, 116, 52, 2, 60);
    int sw = font_.measure_width("搜本书", 24);
    font_.draw_text(canvas, sx + (116 - sw) / 2, top + 51, "搜本书", 24, 20);

    // [关闭] button (x = W - 124, w = 88)
    int cx = W - 124;
    canvas.stroke_rect(cx, top + 16, 88, 52, 2, 60);
    int cw = font_.measure_width("关闭", 24);
    font_.draw_text(canvas, cx + (88 - cw) / 2, top + 51, "关闭", 24, 20);

    canvas.draw_hline(0, top + 84, W, 180);

    // Dictionary switcher tabs / source bar (top + 84 .. top + 144)
    bool has_online = false;
    for (const auto& r : dict_results_) {
        if (r.from_online) { has_online = true; break; }
    }
    int tab_avail_w = (!has_online && !dict_query_.empty()) ? (W - 224) : (W - 80);

    if (dict_results_.size() > 1) {
        int n = static_cast<int>(std::min<size_t>(dict_results_.size(), 4));
        int tw = tab_avail_w / std::max(1, n);
        for (int i = 0; i < n; ++i) {
            int tx = 40 + i * tw;
            bool active = (i == dict_tab_idx_);
            std::string label = dict_results_[static_cast<size_t>(i)].dict_name;
            if (dict_results_[static_cast<size_t>(i)].from_online) label = "在线(有道)";
            font_.draw_text_clipped(canvas, tx + 8, top + 124, tw - 16, label, 24, active ? 0 : 100, active);
            if (active) {
                canvas.fill_rect(tx + 8, top + 138, tw - 16, 4, 0);
            }
        }
    } else if (dict_results_.size() == 1) {
        std::string src = dict_results_[0].dict_name;
        if (dict_results_[0].from_online) {
            src += "  ·  在线查词 (本地词典 " + std::to_string(dict_.local_dict_count()) + " 本)";
        } else {
            src += "  ·  本地离线";
        }
        font_.draw_text_clipped(canvas, 48, top + 124, tab_avail_w - 8, src, 24, 40, !dict_results_[0].from_online);
        if (!dict_results_[0].from_online) {
            int lw = std::min(tab_avail_w - 8, font_.measure_width(src, 24));
            canvas.fill_rect(48, top + 138, lw, 3, 0);
        }
    } else {
        std::string src = "本地词典: " + std::to_string(dict_.local_dict_count()) + " 本";
        font_.draw_text_clipped(canvas, 48, top + 124, tab_avail_w - 8, src, 24, 90);
    }

    if (!has_online && !dict_query_.empty()) {
        int ox = W - 168;
        canvas.stroke_rect(ox, top + 92, 132, 44, 1, 90);
        int ow = font_.measure_width("+ 在线查词", 21);
        font_.draw_text(canvas, ox + (132 - ow) / 2, top + 122, "+ 在线查词", 21, 30);
    }
    canvas.draw_hline(0, top + 144, W, 200);

    // Definition body (top + 148 .. H - 84)
    if (dict_results_.empty()) {
        std::string msg = "未查到「" + dict_query_ + "」的释义";
        font_.draw_text_clipped(canvas, 48, top + 206, W - 96, msg, 30, 0, true);
        if (dict_.local_dict_count() == 0) {
            font_.draw_text_clipped(canvas, 48, top + 260, W - 96,
                                    "当前未安装本地离线词典，联网时将自动调用有道在线查词。", 25, 70);
            font_.draw_text_clipped(canvas, 48, top + 302, W - 96,
                                    "点击右上角「词典」可一键下载免费开源离线词典。", 24, 60);
            font_.draw_text_clipped(canvas, 48, top + 340, W - 96,
                                    "也可手动放入 /mnt/us/weread4kindle/dict/（自动共享 KOReader 词典）", 23, 90);
        } else {
            font_.draw_text_clipped(canvas, 48, top + 260, W - 96,
                                    "本地词典未收录该词条，且当前在线查词无结果。", 25, 70);
            font_.draw_text_clipped(canvas, 48, top + 302, W - 96,
                                    "可尝试缩短选词范围，或点击下方「搜本书」查找上下文。", 24, 90);
        }
    } else {
        int max_pages = std::max(1, static_cast<int>((dict_wrapped_lines_.size() + lines_per_page - 1) / lines_per_page));
        if (dict_page_ >= max_pages) dict_page_ = max_pages - 1;
        size_t start = static_cast<size_t>(dict_page_ * lines_per_page);
        size_t end = std::min(dict_wrapped_lines_.size(), start + lines_per_page);
        for (size_t i = start; i < end; ++i) {
            int row = static_cast<int>(i - start);
            int y = top + 186 + row * 42;
            if (!dict_wrapped_lines_[i].empty()) {
                font_.draw_text_clipped(canvas, 48, y, W - 96, dict_wrapped_lines_[i], 28, 15);
            }
        }
    }

    // Bottom pager bar (H - 84 .. H)
    canvas.draw_hline(0, H - 84, W, 180);
    if (dict_results_.empty()) {
        std::string retry = "点击此处重试在线查词";
        int rw = font_.measure_width(retry, 26);
        font_.draw_text(canvas, (W - rw) / 2, H - 32, retry, 26, 40);
    } else {
        int max_pages = std::max(1, static_cast<int>((dict_wrapped_lines_.size() + lines_per_page - 1) / lines_per_page));
        std::string pinfo = std::to_string(dict_page_ + 1) + " / " + std::to_string(max_pages);
        int pw = font_.measure_width(pinfo, 28);
        font_.draw_text(canvas, (W - pw) / 2, H - 30, pinfo, 28, 20);
        if (dict_page_ > 0) {
            font_.draw_text(canvas, 48, H - 30, "‹ 上一页", 28, 0);
        }
        if (dict_page_ + 1 < max_pages) {
            int nw = font_.measure_width("下一页 ›", 28);
            font_.draw_text(canvas, W - 48 - nw, H - 30, "下一页 ›", 28, 0);
        }
    }
}

void ReaderView::open_dict_manager() {
    dict_.reload_local_dicts();
    dict_local_items_ = dict_.list_local_dicts();
    dict_catalog_ = dict_.list_catalog();
    dict_mgr_tab_ = dict_local_items_.empty() ? 1 : 0;
    dict_mgr_page_ = 0;
    panel_ = PanelMode::DictManager;
    dirty_ = true;
}

void ReaderView::open_dict_wifi_upload() {
    wifi_bg_mode_ = false;
    if (!dict_wifi_) {
        dict_wifi_ = std::make_unique<DictWifiServer>(dict_, cfg_);
    }
    dict_wifi_->start(8088, false);
    last_wifi_rev_ = dict_wifi_->status().revision;
    panel_ = PanelMode::DictWifiUpload;
    dirty_ = true;
}

void ReaderView::open_bg_wifi_upload() {
    wifi_bg_mode_ = true;
    if (!dict_wifi_) {
        dict_wifi_ = std::make_unique<DictWifiServer>(dict_, cfg_);
    }
    dict_wifi_->start(8088, true);
    last_wifi_rev_ = dict_wifi_->status().revision;
    panel_ = PanelMode::DictWifiUpload;
    dirty_ = true;
}

void ReaderView::close_dict_wifi_upload() {
    if (dict_wifi_) dict_wifi_->stop();
    if (wifi_bg_mode_) {
        wifi_bg_mode_ = false;
        load_bg_options();
        bg_page_ = 0;
        panel_ = PanelMode::BgPicker;
        dirty_ = true;
        return;
    }
    dict_.reload_local_dicts();
    dict_local_items_ = dict_.list_local_dicts();
    dict_catalog_ = dict_.list_catalog();
    dict_mgr_tab_ = 0;
    dict_mgr_page_ = 0;
    panel_ = PanelMode::DictManager;
    dirty_ = true;
}

void ReaderView::render_dict_manager(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    // Top bar (0 .. 114): title + [Wi-Fi 传词典] + [返回]
    font_.draw_text(canvas, 48, 72, "离线词典管理", 38, 0, true);
    int wx = W - 368;
    canvas.fill_rect(wx, 30, 204, 54, 242);
    canvas.stroke_rect(wx, 30, 204, 54, 2, 0);
    int ww = font_.measure_width("Wi-Fi 传词典", 24);
    font_.draw_text(canvas, wx + (204 - ww) / 2, 65, "Wi-Fi 传词典", 24, 0, true);

    int bx = W - 148;
    canvas.stroke_rect(bx, 30, 104, 54, 2, 40);
    int bw = font_.measure_width("返回", 26);
    font_.draw_text(canvas, bx + (104 - bw) / 2, 66, "返回", 26, 0);
    canvas.draw_hline(0, 114, W, 120);

    // 2-Tab switcher (114 .. 176): [已安装词典 (N)] | [免费词典下载]
    auto dp = dict_.download_progress();
    std::string tab0_lbl = "已安装词典 (" + std::to_string(dict_local_items_.size()) + ")";
    std::string tab1_lbl = dp.active
        ? ("免费词典下载 (" + std::to_string(dp.pct) + "%)")
        : "免费词典下载";
    int t0w = font_.measure_width(tab0_lbl, 28, dict_mgr_tab_ == 0);
    int t1w = font_.measure_width(tab1_lbl, 28, dict_mgr_tab_ == 1);
    font_.draw_text(canvas, (W / 2 - t0w) / 2, 156, tab0_lbl, 28, dict_mgr_tab_ == 0 ? 0 : 110, dict_mgr_tab_ == 0);
    font_.draw_text(canvas, W / 2 + (W / 2 - t1w) / 2, 156, tab1_lbl, 28, dict_mgr_tab_ == 1 ? 0 : 110, dict_mgr_tab_ == 1);
    canvas.draw_vline(W / 2, 128, 34, 200);
    canvas.draw_hline(0, 175, W, 180);
    if (dict_mgr_tab_ == 0) {
        canvas.fill_rect(48, 172, W / 2 - 96, 4, 0);
    } else {
        canvas.fill_rect(W / 2 + 48, 172, W / 2 - 96, 4, 0);
    }

    if (dict_mgr_tab_ == 0) {
        // Tab 0: Installed local dictionaries with Up / Down priority & Delete
        font_.draw_text_clipped(canvas, 48, 212, W - 96,
                                "查词按以下顺序优先匹配（点 ↑ ↓ 调整顺序，支持删除本机导入词典）", 23, 80);

        if (dict_local_items_.empty()) {
            font_.draw_text_clipped(canvas, 48, 310, W - 96,
                                    "暂未检测到本地离线词典。", 30, 50, true);
            font_.draw_text_clipped(canvas, 48, 360, W - 96,
                                    "可点击上方「免费词典下载」后台下载，或点右上角「Wi-Fi 传词典」导入。", 24, 90);
        } else {
            const int per_page = std::max(1, (H - 232 - 144) / 116);
            const int max_pages = std::max(1, static_cast<int>((dict_local_items_.size() + per_page - 1) / per_page));
            if (dict_mgr_page_ >= max_pages) dict_mgr_page_ = max_pages - 1;
            const int start = dict_mgr_page_ * per_page;
            const int end = std::min(static_cast<int>(dict_local_items_.size()), start + per_page);

            const int del_x = W - 48 - 104 - 16;
            const int dn_x  = del_x - 10 - 68;
            const int up_x  = dn_x - 10 - 68;
            const int text_max_w = std::max(120, up_x - 72 - 18);

            for (int idx = start; idx < end; ++idx) {
                const auto& item = dict_local_items_[static_cast<size_t>(idx)];
                int row = idx - start;
                int ry = 232 + row * 116;
                canvas.stroke_rect(48, ry, W - 96, 104, 1, 180);

                std::string title_line = std::to_string(idx + 1) + ". " + item.name;
                font_.draw_text_clipped(canvas, 70, ry + 45, text_max_w, title_line, 28, 0, true);

                char szbuf[32];
                if (item.total_bytes >= 1048576) {
                    std::snprintf(szbuf, sizeof(szbuf), "%.1f MB", item.total_bytes / 1048576.0);
                } else {
                    std::snprintf(szbuf, sizeof(szbuf), "%lld KB",
                                  static_cast<long long>(std::max<int64_t>(1, item.total_bytes / 1024)));
                }
                std::string meta = std::string(szbuf) + (item.is_koreader ? "  ·  KOReader 共享" : "  ·  本机词典");
                font_.draw_text_clipped(canvas, 70, ry + 83, text_max_w, meta, 22, 85);

                // [ ↑ ] button
                bool can_up = (idx > 0);
                canvas.stroke_rect(up_x, ry + 24, 68, 56, can_up ? 2 : 1, can_up ? 30 : 195);
                int uw = font_.measure_width("↑", 28);
                font_.draw_text(canvas, up_x + (68 - uw) / 2, ry + 62, "↑", 28, can_up ? 0 : 195, can_up);

                // [ ↓ ] button
                bool can_dn = (idx + 1 < static_cast<int>(dict_local_items_.size()));
                canvas.stroke_rect(dn_x, ry + 24, 68, 56, can_dn ? 2 : 1, can_dn ? 30 : 195);
                int dw = font_.measure_width("↓", 28);
                font_.draw_text(canvas, dn_x + (68 - dw) / 2, ry + 62, "↓", 28, can_dn ? 0 : 195, can_dn);

                // [ 删除 ] or [ 共享 ] button
                if (item.deletable) {
                    canvas.stroke_rect(del_x, ry + 24, 104, 56, 2, 90);
                    int rw = font_.measure_width("删除", 24);
                    font_.draw_text(canvas, del_x + (104 - rw) / 2, ry + 61, "删除", 24, 40);
                } else {
                    canvas.stroke_rect(del_x, ry + 24, 104, 56, 1, 195);
                    int rw = font_.measure_width("共享", 23);
                    font_.draw_text(canvas, del_x + (104 - rw) / 2, ry + 61, "共享", 23, 150);
                }
            }

            if (max_pages > 1) {
                int py = H - 102;
                std::string pinfo = std::to_string(dict_mgr_page_ + 1) + " / " + std::to_string(max_pages);
                int pw = font_.measure_width(pinfo, 25);
                font_.draw_text(canvas, (W - pw) / 2, py, pinfo, 25, 60);
                if (dict_mgr_page_ > 0) font_.draw_text(canvas, 56, py, "‹ 上一页", 26, 0);
                if (dict_mgr_page_ + 1 < max_pages) {
                    int nw = font_.measure_width("下一页 ›", 26);
                    font_.draw_text(canvas, W - 56 - nw, py, "下一页 ›", 26, 0);
                }
            }
        }
    } else {
        // Tab 1: Free open-source StarDict one-click background download catalog
        for (int i = 0; i < static_cast<int>(dict_catalog_.size()); ++i) {
            const auto& it = dict_catalog_[static_cast<size_t>(i)];
            int ry = 204 + i * 144;
            canvas.stroke_rect(48, ry, W - 96, 132, 1, 180);

            font_.draw_text_clipped(canvas, 72, ry + 44, W - 320, it.name, 29, 0, true);
            font_.draw_text_clipped(canvas, 72, ry + 82, W - 320, it.desc, 22, 70);

            bool is_dl = (dp.active && dp.dict_id == it.id);
            char szbuf[32];
            std::snprintf(szbuf, sizeof(szbuf), "约 %.1f MB", it.approx_bytes / 1048576.0);
            std::string meta = std::string(szbuf);
            if (is_dl) {
                meta += dp.extracting ? "  ·  后台解压安装中..." : ("  ·  后台下载中 " + std::to_string(dp.pct) + "%");
            } else {
                meta += it.installed ? "  ·  已安装" : "  ·  未安装";
            }
            font_.draw_text_clipped(canvas, 72, ry + 114, W - 320, meta, 21, (it.installed || is_dl) ? 20 : 110);

            if (is_dl) {
                int ax = W - 216;
                canvas.stroke_rect(ax, ry + 38, 148, 56, 2, 0);
                std::string lbl = dp.extracting ? "解压中" : (std::to_string(dp.pct) + "% 取消");
                int aw = font_.measure_width(lbl, 23);
                font_.draw_text(canvas, ax + (148 - aw) / 2, ry + 74, lbl, 23, 0, true);
            } else if (it.installed) {
                int ax = W - 196;
                canvas.stroke_rect(ax, ry + 38, 128, 56, 2, 100);
                int aw = font_.measure_width("删除", 25);
                font_.draw_text(canvas, ax + (128 - aw) / 2, ry + 75, "删除", 25, 50);
            } else {
                int ax = W - 196;
                canvas.fill_rect(ax, ry + 38, 128, 56, 0);
                int aw = font_.measure_width("下载", 25);
                font_.draw_text(canvas, ax + (128 - aw) / 2, ry + 75, "下载", 25, 255, true);
            }
        }
    }

    // Bottom hint / toast bar
    canvas.draw_hline(0, H - 84, W, 180);
    std::string footer = !toast_msg_.empty()
        ? toast_msg_
        : "联网查词自动包含萌典(古汉语/典故)与有道，支持简繁互通";
    font_.draw_text_clipped(canvas, 48, H - 32, W - 96, footer, 23, !toast_msg_.empty() ? 0 : 100);
}

void ReaderView::render_dict_wifi_upload(Canvas& canvas) {
    const int W = canvas.width();
    const int H = canvas.height();
    canvas.clear(255);

    // Top bar
    font_.draw_text(canvas, 48, 72, wifi_bg_mode_ ? "Wi-Fi 传背景图" : "Wi-Fi 传词典", 38, 0, true);
    int bx = W - 228;
    canvas.stroke_rect(bx, 30, 184, 54, 2, 0);
    int bw = font_.measure_width("停止并返回", 25);
    font_.draw_text(canvas, bx + (184 - bw) / 2, 66, "停止并返回", 25, 0, true);
    canvas.draw_hline(0, 114, W, 120);

    DictWifiStatus ws = dict_wifi_ ? dict_wifi_->status() : DictWifiStatus{};
    std::string url = ws.url.empty() ? "未检测到 Wi-Fi 连接" : ws.url;

    // QR Code in upper center for instant phone scan
    int qr_center_y = 350;
    QrCode qr;
    if (ws.running && !ws.url.empty() && QrCode::encode_text(ws.url, qr)) {
        qr.draw(canvas, W / 2, qr_center_y, 340);
    } else {
        canvas.stroke_rect(W / 2 - 150, qr_center_y - 150, 300, 300, 2, 160);
        int tw = font_.measure_width("等待 Wi-Fi", 28);
        font_.draw_text(canvas, (W - tw) / 2, qr_center_y + 10, "等待 Wi-Fi", 28, 100);
    }

    // Large bold URL box
    int url_y = 590;
    canvas.fill_rect(64, url_y - 48, W - 128, 74, 244);
    canvas.stroke_rect(64, url_y - 48, W - 128, 74, 2, 0);
    int uw = font_.measure_width(url, 36);
    font_.draw_text_clipped(canvas, std::max(80, (W - uw) / 2), url_y, W - 160, url, 36, 0, true);

    // 4-step instructions
    int gy = 696;
    font_.draw_text(canvas, 72, gy, "使用步骤：", 28, 0, true);
    font_.draw_text_clipped(canvas, 72, gy + 50, W - 144, "1. 确保手机或电脑与 Kindle 连接同一个 Wi-Fi 网络", 26, 40);
    font_.draw_text_clipped(canvas, 72, gy + 96, W - 144, "2. 手机扫码，或在浏览器地址栏输入上方网址", 26, 40);
    if (wifi_bg_mode_) {
        font_.draw_text_clipped(canvas, 72, gy + 142, W - 144, "3. 从手机相册或电脑选择 JPG / PNG 图片上传（支持多选）", 26, 40);
        font_.draw_text_clipped(canvas, 72, gy + 188, W - 144, "4. 上传完成后点「停止并返回」即可在阅读背景中选用", 26, 40);
    } else {
        font_.draw_text_clipped(canvas, 72, gy + 142, W - 144, "3. 上传任意 StarDict 词典 .zip 包（或直接粘贴网盘/NAS直链）", 26, 40);
        font_.draw_text_clipped(canvas, 72, gy + 188, W - 144, "4. 上传后 Kindle 自动流式解压到 dict 目录，立即生效", 26, 40);
    }

    // Live status card
    int sy = 960;
    canvas.fill_rect(64, sy, W - 128, 160, 248);
    canvas.stroke_rect(64, sy, W - 128, 160, 2, 120);
    std::string st_hdr = wifi_bg_mode_
        ? ("当前状态（本次已导入 " + std::to_string(ws.imported_count) + " 张背景图）")
        : ("当前状态（本次已导入 " + std::to_string(ws.imported_count) + " 本词典）");
    font_.draw_text(canvas, 92, sy + 52, st_hdr, 26, 70, true);
    font_.draw_text_clipped(canvas, 92, sy + 112, W - 184,
                            ws.message.empty() ? "等待手机或电脑连接上传..." : ws.message, 30, 0, true);

    // Bottom hint
    canvas.draw_hline(0, H - 84, W, 180);
    font_.draw_text_clipped(canvas, 48, H - 32, W - 96,
                            wifi_bg_mode_
                                ? "提示：传图期间请保持 Kindle 亮屏；完成后点击右上角「停止并返回」选用新背景。"
                                : "提示：传词典期间请保持 Kindle 亮屏；完成后点击右上角「停止并返回」关闭服务。",
                            23, 90);
}

} // namespace wr
