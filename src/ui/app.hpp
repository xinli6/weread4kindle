#pragma once
#include "core/config.hpp"
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "ui/login_view.hpp"
#include "ui/pinyin_engine.hpp"
#include "ui/profile_view.hpp"
#include "ui/reader_view.hpp"
#include "ui/search_view.hpp"
#include "ui/shelf_view.hpp"
#include "weread/api.hpp"
#include "weread/auth.hpp"
#include "weread/dict_service.hpp"
#include "weread/download_manager.hpp"
#include "weread/http_client.hpp"
#include "weread/sync.hpp"
#include <memory>

namespace wr {

class App {
public:
    App();
    int run();
    void request_quit();

private:
    enum class Screen { Login, Shelf, Search, Profile, Reader };

    AppConfig cfg_;
    std::unique_ptr<Display> display_;
    std::unique_ptr<Input> input_;
    std::unique_ptr<Canvas> canvas_;
    FontEngine font_;
    PinyinEngine pinyin_;
    HttpClient http_;
    std::unique_ptr<AuthService> auth_;
    std::unique_ptr<WeReadApi> api_;
    std::unique_ptr<DictService> dict_;
    std::unique_ptr<DownloadManager> download_mgr_;
    std::unique_ptr<SyncService> sync_;

    std::unique_ptr<LoginView> login_view_;
    std::unique_ptr<ShelfView> shelf_view_;
    std::unique_ptr<SearchView> search_view_;
    std::unique_ptr<ProfileView> profile_view_;
    std::unique_ptr<ReaderView> reader_view_;

    Screen screen_ = Screen::Login;
    bool running_ = true;
    bool locked_ = false;
    int saved_frontlight_ = -1;
    int64_t last_dl_keepalive_ = 0;
    BookItem last_read_book_;

    void enter_lock_screen();
    void exit_lock_screen();
};

} // namespace wr
