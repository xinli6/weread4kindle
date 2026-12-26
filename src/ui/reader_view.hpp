#pragma once
#include "core/config.hpp"
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/paginator.hpp"
#include "weread/api.hpp"
#include "weread/sync.hpp"
#include <atomic>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace wr {

enum class ReaderAction {
    None,
    BackToShelf,
    Quit
};

class ReaderView {
public:
    ReaderView(WeReadApi& api, SyncService& sync, FontEngine& font, AppConfig& cfg,
               Display& display, Input& input);
    ~ReaderView();

    bool open_book(const BookItem& book);
    void close_book();
    const BookItem& current_book() const { return book_; }

    ReaderAction handle_event(const InputEvent& ev);
    void tick(int64_t now_sec);
    void render(Canvas& canvas, bool force_full_refresh = false);

private:
    enum class PanelMode {
        None,
        MainMenu,      // Official E-Ink top bar + bottom progress & 4-tab bar
        Typography,    // Official "Aa" half-screen panel (font size, spacing, margin, font entry)
        FontPicker,    // Official half-screen font list (live preview in top half!)
        Brightness,    // Official half-screen frontlight control
        Toc,           // Chapter list
        ImageViewer    // Full-screen illustration lightbox with 90° rotation
    };

    bool load_chapter(int chapter_list_idx, bool jump_to_end, int target_offset = 0, bool force_refresh = false);
    void repaginate_current();
    void update_sync_position();
    void prefetch_next_chapter();
    void start_background_download(bool force_refresh = false);
    void stop_background_download();
    void run_font_download(Canvas& canvas, int font_idx);
    std::string current_font_display_name() const;

    void render_top_bar(Canvas& canvas);
    void render_main_menu(Canvas& canvas);
    void render_typography_panel(Canvas& canvas);
    void render_font_panel(Canvas& canvas);
    void render_brightness_panel(Canvas& canvas);
    void render_toc_overlay(Canvas& canvas);
    void render_image_viewer(Canvas& canvas);

    // Hierarchical TOC helpers
    int toc_min_level() const;
    bool toc_has_hierarchy() const;
    bool toc_group_has_children(int idx) const;
    std::vector<int> build_visible_toc() const;
    void jump_toc_to_current();

    WeReadApi& api_;
    SyncService& sync_;
    FontEngine& font_;
    AppConfig& cfg_;
    Display& display_;
    Input& input_;

    BookItem book_;
    std::vector<ChapterInfo> chapters_;
    int cur_chapter_pos_ = 0;
    std::vector<ContentBlock> cur_blocks_;
    std::vector<PageLayout> pages_;
    int cur_page_ = 0;

    PanelMode panel_ = PanelMode::None;
    std::string viewer_img_url_;
    std::vector<std::string> viewer_img_urls_;
    int viewer_img_idx_ = 0;
    int viewer_rotation_ = 0;
    bool viewer_high_contrast_ = false;
    bool viewer_fit_width_ = false;
    int viewer_scroll_y_ = 0;
    int viewer_img_total_h_ = 0;
    int pending_font_download_idx_ = -1;
    std::vector<FontItem> fonts_;
    int font_page_ = 0;
    int toc_page_ = 0;
    bool toc_top_only_ = false;
    std::set<int> toc_collapsed_groups_;
    int turns_since_full_ = 0;
    bool dirty_ = true;
    bool footer_dirty_ = false;
    std::string error_msg_;
    std::string toast_msg_;

    // Background full-book download state (no blocking popup!)
    std::thread dl_thread_;
    std::atomic<bool> dl_active_{false};
    std::atomic<bool> dl_cancel_{false};
    std::atomic<int> dl_done_{0};
    std::atomic<int> dl_total_{0};
    int last_rendered_dl_done_ = -1;
};

} // namespace wr
