#pragma once
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/image.hpp"
#include "weread/api.hpp"
#include "weread/download_manager.hpp"
#include <map>
#include <string>
#include <vector>

namespace wr {

enum class ShelfAction {
    None,
    OpenBook,
    OpenSearch,
    OpenProfile,
    NeedLogin,
    Quit
};

class ShelfView {
public:
    ShelfView(WeReadApi& api, DownloadManager& download_mgr, FontEngine& font);

    void enter(bool prefer_cache = false);
    void resume(); // Instant return from Reader without blocking network reload
    void tick(int64_t now_sec);
    void bump_book_to_top(const std::string& book_id); // Move just-read book to slot #1 & page 0
    void clear_state();
    void clear_cover_cache() { cover_cache_.clear(); dirty_ = true; }
    const std::vector<BookItem>& books() const { return books_; }
    ShelfAction handle_event(const InputEvent& ev, BookItem& selected_book);
    void render(Canvas& canvas, Display& display, bool full_refresh);

private:
    void reload(bool prefer_cache = false);
    int total_pages() const;
    void open_book_detail(const BookItem& book);
    void toggle_book_pin(const std::string& book_id);
    void render_book_detail(Canvas& canvas, Display& display, bool full_refresh);
    void draw_mp_cover(Canvas& canvas, const BookItem& b, int cx, int cy, int cover_w, int cover_h);

    WeReadApi& api_;
    DownloadManager& download_mgr_;
    FontEngine& font_;
    std::vector<BookItem> books_;
    std::map<std::string, GrayImage> cover_cache_;
    std::map<std::string, std::string> mp_title_cache_;
    int page_ = 0;
    int view_w_ = 1072;
    int view_h_ = 1448;
    int cols_ = 3;
    int rows_ = 3;
    int items_per_page() const { return cols_ * rows_; }
    std::string status_msg_;
    bool dirty_ = true;
    bool partial_refresh_next_ = false;
    bool allow_mp_net_refresh_ = false;

    // Live background download status tracking on Shelf
    int last_dl_done_ = -1;
    int last_dl_queued_ = -1;
    int64_t last_dl_render_time_ = 0;
    std::string last_dl_book_;
    std::string dl_toast_;
    int64_t dl_toast_until_ = 0;

    // Long-press Book Detail / Synopsis overlay
    bool detail_open_ = false;
    bool detail_show_toc_ = false;
    BookItem detail_shelf_book_;
    BookDetailInfo detail_info_;
    GrayImage detail_cover_cache_;
    std::string detail_cover_book_id_;
    std::vector<std::string> detail_intro_lines_;
    std::vector<ChapterInfo> detail_chapters_;
    int detail_intro_page_ = 0;
    int detail_toc_page_ = 0;
};

} // namespace wr
