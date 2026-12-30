#pragma once
#include "core/config.hpp"
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/image.hpp"
#include "weread/api.hpp"
#include "weread/sync.hpp"
#include <string>
#include <vector>

namespace wr {

enum class ProfileAction {
    None,
    BackToShelf,
    OpenBook,
    Logout,
    Quit
};

class ProfileView {
public:
    ProfileView(WeReadApi& api, SyncService& sync, FontEngine& font, AppConfig& cfg);

    void enter(const std::vector<BookItem>& shelf_books);
    ProfileAction handle_event(const InputEvent& ev);
    void render(Canvas& canvas, Display& display, bool full_refresh);
    const BookItem& selected_book() const { return selected_book_; }

private:
    enum class SubView { Main, Top10, OfflineBooks, ApiKeyInput };

    void refresh_official_stats(const std::string& mode);
    void enrich_top_books_from_shelf(std::vector<BookItem>& books) const;

    WeReadApi& api_;
    SyncService& sync_;
    FontEngine& font_;
    AppConfig& cfg_;

    UserProfile profile_;
    GrayImage avatar_img_;
    bool has_avatar_ = false;
    std::string cached_avatar_vid_;

    std::vector<BookItem> shelf_books_;
    std::vector<BookItem> offline_list_;
    std::vector<BookItem> shelf_top_books_;
    int total_books_ = 0;
    int finished_books_ = 0;
    int reading_books_ = 0;
    int offline_books_ = 0;
    int64_t shelf_reading_sec_ = 0;

    // Official /readdata/detail stats (when cfg_.weread_api_key is configured)
    ReadingStats official_overall_;
    ReadingStats active_stats_;
    std::string stats_mode_ = "overall"; // overall | annually | monthly | weekly
    int stats_tab_ = 0;                  // 0 = Top 10 books, 1 = Category breakdown
    std::string stats_error_;

    BookItem selected_book_;
    SubView sub_view_ = SubView::Main;
    int offline_page_ = 0;

    // In-app API Key keyboard draft state
    std::string api_key_draft_;
    bool kb_shift_ = false;
    std::string api_key_status_;

    int view_w_ = 1072;
    int view_h_ = 1448;
    bool confirm_logout_ = false;
    bool dirty_ = true;
    bool need_post_paint_refresh_ = false;
    int64_t last_profile_sync_time_ = 0;

    // OTA online update state
    UpdateInfo update_info_;
    bool update_checked_ = false;
    bool update_installed_ = false;
    int pending_ota_action_ = 0;   // 0=none, 1=check, 2=download+install
    int update_progress_pct_ = -1; // -1=hidden, 0..100=show live progress bar
    std::string update_status_;
};

} // namespace wr
