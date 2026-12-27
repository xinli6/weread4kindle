#pragma once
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
    Logout,
    Quit
};

class ProfileView {
public:
    ProfileView(WeReadApi& api, SyncService& sync, FontEngine& font);

    void enter(const std::vector<BookItem>& shelf_books);
    ProfileAction handle_event(const InputEvent& ev);
    void render(Canvas& canvas, Display& display, bool full_refresh);

private:
    WeReadApi& api_;
    SyncService& sync_;
    FontEngine& font_;

    UserProfile profile_;
    GrayImage avatar_img_;
    bool has_avatar_ = false;
    std::string cached_avatar_vid_;

    int total_books_ = 0;
    int finished_books_ = 0;
    int reading_books_ = 0;
    int offline_books_ = 0;

    int view_w_ = 1072;
    int view_h_ = 1448;
    bool confirm_logout_ = false;
    bool dirty_ = true;

    // OTA online update state
    UpdateInfo update_info_;
    bool update_checked_ = false;
    bool update_installed_ = false;
    std::string update_status_;
};

} // namespace wr
