#pragma once
#include "core/config.hpp"
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/image.hpp"
#include "render/paginator.hpp"
#include "ui/pinyin_engine.hpp"
#include "ui/pinyin_keyboard.hpp"
#include "weread/api.hpp"
#include "weread/dict_service.hpp"
#include "weread/dict_wifi_server.hpp"
#include "weread/download_manager.hpp"
#include "weread/sync.hpp"
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace wr {

enum class ReaderAction {
    None,
    BackToShelf,
    Quit
};

class ReaderView {
public:
    ReaderView(WeReadApi& api, DictService& dict, DownloadManager& download_mgr, SyncService& sync, FontEngine& font,
               PinyinEngine& pinyin, AppConfig& cfg, Display& display, Input& input);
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
        Typography,    // Official "Aa" half-screen panel (font size, spacing, margin, font & bg entry)
        FontPicker,    // Official half-screen font list (live preview in top half!)
        BgPicker,      // Half-screen reading background shade & image picker (live preview!)
        Brightness,    // Official half-screen frontlight control
        Toc,           // Chapter list
        BookSearch,    // In-book full-text instant search
        WriteThought,  // Compose & publish personal thought on selected passage
        NoteDetail,    // Popover card viewing a tapped highlight / thought in-text
        DictPopup,     // Half-screen offline StarDict + online fallback dictionary card
        DictManager,   // Full-screen free open-source StarDict downloader & local dict manager
        DictWifiUpload,// Embedded LAN HTTP server + QR code for uploading .zip dicts from phone/PC
        BookDetail,    // Book synopsis & metadata card (opened by tapping top-bar title)
        ImageViewer    // Full-screen illustration lightbox with 90° rotation
    };

    bool load_chapter(int chapter_list_idx, bool jump_to_end, int target_offset = 0, bool force_refresh = false);
    void repaginate_current();
    void update_sync_position();
    void prefetch_next_chapter();
    void start_background_download(bool force_refresh = false);
    void run_font_download(Canvas& canvas, int font_idx);
    std::string current_font_display_name() const;
    void load_bg_options();
    std::string current_bg_display_name() const;
    void ensure_bg_image_loaded(int W, int H);
    void fill_reading_bg(Canvas& canvas);
    void fill_reading_bg_rect(Canvas& canvas, int rx, int ry, int rw, int rh);

    void render_top_bar(Canvas& canvas);
    void render_main_menu(Canvas& canvas);
    void render_typography_panel(Canvas& canvas);
    void render_font_panel(Canvas& canvas);
    void render_bg_panel(Canvas& canvas);
    void render_brightness_panel(Canvas& canvas);
    void render_toc_overlay(Canvas& canvas);
    void render_book_search(Canvas& canvas);
    void render_write_thought(Canvas& canvas);
    void render_dict_popup(Canvas& canvas);
    void render_dict_manager(Canvas& canvas);
    void render_dict_wifi_upload(Canvas& canvas);
    void render_book_detail(Canvas& canvas);
    void render_image_viewer(Canvas& canvas);
    void open_dict_lookup(const std::string& word);
    void open_dict_manager();
    void open_dict_wifi_upload();
    void open_bg_wifi_upload();
    void close_dict_wifi_upload();
    void rebuild_dict_lines();
    void open_book_detail();

    // Write Thought composer helpers
    void open_write_thought(const std::string& quote, int ch_start, int ch_end);
    void handle_thought_keyboard_tap(int x, int y);
    void submit_thought();

    // In-book search helpers
    void open_book_search();
    void load_bs_history();
    void save_bs_history() const;
    void record_bs_history(const std::string& q);
    void run_book_search(bool hide_kb);
    void handle_bs_keyboard_tap(int x, int y);
    void jump_to_search_hit(const BookSearchHit& hit, int hit_idx = -1, bool preserve_jump_back = false);
    void load_book_notes(bool force_reload = false);
    void sort_book_notes();
    void jump_to_note(const BookNoteItem& note);
    bool export_notes_to_pdf();

    // Per-book bookmarks (local offline cache + two-way WeRead cloud sync via type=0)
    std::string bookmarks_file_path() const;
    void load_bookmarks();
    void save_bookmarks() const;
    void sync_cloud_bookmarks(bool force = false);
    int find_current_page_bookmark_idx() const;
    void toggle_current_bookmark();
    void jump_to_bookmark(const PageBookmarkItem& bm);

    // Native-grade text selection & highlighting helpers
    struct PageCharBox {
        int line_idx = 0;
        int x0 = 0, x1 = 0;
        int y_top = 0, y_base = 0;
        size_t byte_pos = 0;
        size_t byte_len = 0;
    };
    void build_page_char_boxes();
    int hit_test_char(int x, int y) const;
    std::string selected_plain_text(int& out_start_byte, int& out_end_byte) const;
    int find_overlapping_note_idx() const;
    void draw_page_highlights_and_selection(Canvas& canvas, bool for_drag_only = false);
    void invert_active_selection(Canvas& canvas) const;
    void draw_selection_handles(Canvas& canvas) const;
    void draw_selection_menu(Canvas& canvas);
    void render_note_detail_panel(Canvas& canvas);
    Rect selection_menu_rect() const;

    // Hierarchical TOC helpers
    int toc_min_level() const;
    bool toc_has_hierarchy() const;
    bool toc_group_has_children(int idx) const;
    std::vector<int> build_visible_toc() const;
    void jump_toc_to_current();

    WeReadApi& api_;
    DictService& dict_;
    DownloadManager& download_mgr_;
    SyncService& sync_;
    FontEngine& font_;
    PinyinEngine& pinyin_;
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
    int viewer_zoom_pct_ = 100;     // 100 (fit), 150 (1.5x), 200 (2x)
    int viewer_scroll_x_ = 0;
    int viewer_scroll_y_ = 0;
    bool viewer_center_pan_ = false;
    int viewer_img_total_w_ = 0;
    int viewer_img_total_h_ = 0;
    std::string viewer_cache_key_;
    GrayImage viewer_cached_img_;
    int pending_font_download_idx_ = -1;
    std::vector<FontItem> fonts_;
    int font_page_ = 0;
    struct BgOption {
        std::string name;
        std::string path; // empty = solid bg_gray color
    };
    std::vector<BgOption> bg_options_;
    int bg_page_ = 0;
    GrayImage bg_img_cache_;
    std::string bg_img_cache_path_;
    int toc_page_ = 0;
    bool toc_top_only_ = false;
    std::set<int> toc_collapsed_groups_;

    // My Book Notes & Bookmarks inside TOC overlay
    enum class TocTab { Chapters, Bookmarks, Notes };
    TocTab toc_tab_ = TocTab::Chapters;
    bool notes_sort_by_time_ = false;
    std::vector<BookNoteItem> notes_;
    bool notes_loaded_ = false;
    int notes_page_ = 0;
    std::string notes_status_;
    std::vector<PageBookmarkItem> bookmarks_;
    bool bookmarks_synced_ = false;
    int bookmarks_page_ = 0;

    // In-book full-text instant search state
    PinyinKeyboard bs_kb_;
    std::string bs_query_;
    bool bs_kb_visible_ = true;
    bool bs_fast_kb_dirty_ = false;
    std::vector<BookSearchHit> bs_hits_;
    int bs_page_ = 0;
    int bs_active_hit_idx_ = -1;
    std::string bs_highlight_query_;
    std::string bs_status_;
    std::vector<std::string> bs_history_;
    bool bs_history_loaded_ = false;
    struct HistoryChip {
        int x = 0, y = 0, w = 0, h = 0;
        std::string text;
    };
    mutable std::vector<HistoryChip> bs_history_chips_;

    // Half-screen dictionary lookup, background downloader & Wi-Fi upload state
    std::string dict_query_;
    std::vector<DictEntryResult> dict_results_;
    int dict_tab_idx_ = 0;
    int dict_page_ = 0;
    std::vector<std::string> dict_wrapped_lines_;
    std::vector<DictCatalogItem> dict_catalog_;
    std::vector<LocalDictItem> dict_local_items_;
    int dict_mgr_tab_ = 0;  // 0 = 已安装词典(排序/删除), 1 = 免费词典下载
    int dict_mgr_page_ = 0;
    uint64_t last_dict_dl_rev_ = 0;
    std::unique_ptr<DictWifiServer> dict_wifi_;
    bool wifi_bg_mode_ = false;
    uint64_t last_wifi_rev_ = 0;

    // Jump-back state (return to previous page after in-book search or TOC jump)
    bool has_jump_back_ = false;
    int jump_back_chapter_ = 0;
    int jump_back_page_ = 0;

    // Text selection & highlighting state
    struct PageNoteBox {
        int note_idx = -1;
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    };
    std::vector<PageCharBox> page_chars_;
    std::vector<PageNoteBox> page_note_boxes_;
    int active_note_idx_ = -1;
    std::string page_plain_text_;
    int page_chars_chapter_ = -1;
    int page_chars_page_ = -1;
    bool sel_active_ = false;
    bool sel_dragging_ = false;
    bool sel_has_moved_ = false;
    int sel_press_x_ = 0;
    int sel_press_y_ = 0;
    bool sel_menu_open_ = false;
    bool sel_fast_drag_dirty_ = false;
    int sel_anchor_ = -1;
    int sel_end_ = -1;
    int sel_prev_end_ = -1;

    // Book detail / synopsis state
    BookDetailInfo book_detail_;
    std::vector<std::string> detail_intro_lines_;
    int detail_intro_page_ = 0;

    // Write Thought composer state
    PinyinKeyboard th_kb_;
    std::string th_quote_;
    std::string th_text_;
    bool th_fast_kb_dirty_ = false;
    int th_start_off_ = 0;
    int th_end_off_ = 0;
    int turns_since_full_ = 0;
    bool prev_page_had_images_ = false;
    bool dirty_ = true;
    bool footer_dirty_ = false;
    std::string error_msg_;
    std::string toast_msg_;

    // Background download progress tracking for footer updates (owned by DownloadManager!)
    int last_rendered_dl_done_ = -1;
    std::string last_rendered_dl_book_;
};

} // namespace wr
