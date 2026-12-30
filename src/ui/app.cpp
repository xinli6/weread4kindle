#include "ui/app.hpp"
#include "core/log.hpp"
#include "render/image.hpp"
#include <cstdlib>
#include <ctime>
#include <unistd.h>

namespace wr {

App::App() = default;

void App::request_quit() {
    running_ = false;
}

int App::run() {
    cfg_.load();

    display_ = create_display();
    if (!display_->init()) {
        log_error("App", "Display initialization failed");
        return 1;
    }

    input_ = create_input();
    if (!input_->init(display_->width(), display_->height())) {
        log_warn("App", "Input initialization returned false; continuing");
    }

    canvas_ = std::make_unique<Canvas>(display_->width(), display_->height());
    font_.init(cfg_.font_path);
    // Lazy-load Google Pinyin dictionary on first Search open for instant app startup!

    auth_ = std::make_unique<AuthService>(http_, cfg_);
    api_ = std::make_unique<WeReadApi>(http_, cfg_);
    dict_ = std::make_unique<DictService>(http_, cfg_);
    download_mgr_ = std::make_unique<DownloadManager>(*api_);
    sync_ = std::make_unique<SyncService>(http_, cfg_);

    login_view_ = std::make_unique<LoginView>(*auth_, font_);
    shelf_view_ = std::make_unique<ShelfView>(*api_, *download_mgr_, font_);
    search_view_ = std::make_unique<SearchView>(*api_, font_, pinyin_);
    profile_view_ = std::make_unique<ProfileView>(*api_, *sync_, font_, cfg_);
    reader_view_ = std::make_unique<ReaderView>(*api_, *dict_, *download_mgr_, *sync_, font_, pinyin_, cfg_, *display_, *input_);

    // Restore session or enter QR login (prefer cached shelf for instant startup!)
    if (auth_->restore_session()) {
        screen_ = Screen::Shelf;
        shelf_view_->enter(true);
        shelf_view_->render(*canvas_, *display_, true);
        sync_->flush_offline_queue();
    } else {
        screen_ = Screen::Login;
        login_view_->enter();
        login_view_->render(*canvas_, *display_, true);
    }

    while (running_) {
        InputEvent ev = input_->poll(500);
        int64_t now = static_cast<int64_t>(std::time(nullptr));

        // Handle Kindle powerd sleep/wake (Power button, magnetic cover, auto-sleep)
        if (ev.type == EventType::Sleep) {
            if (!locked_) {
                enter_lock_screen();
            }
            continue;
        }
        if (ev.type == EventType::Wake) {
            if (locked_) {
                exit_lock_screen();
            }
            continue;
        }
        if (locked_) {
            // Ignore accidental taps / PagePress squeezes while asleep
            continue;
        }

        // Background 35s-paced offline reading time replay on any screen (Shelf, Reader, Wake +4s)
        if (sync_ && screen_ != Screen::Login) {
            sync_->flush_offline_queue(now);
        }

#ifdef TARGET_KINDLE
        // Keep Kindle awake while background offline downloads are actively running
        if (download_mgr_ && download_mgr_->has_pending_work() && (now - last_dl_keepalive_ >= 30)) {
            last_dl_keepalive_ = now;
            int rc = std::system("lipc-set-prop com.lab126.powerd touchScreenSaverTimeout 1 >/dev/null 2>&1");
            (void)rc;
        }
#endif

        if (screen_ == Screen::Login) {
            auto r = login_view_->handle_event(ev);
            if (r == LoginResult::Ongoing) r = login_view_->tick(now);
            if (r == LoginResult::Quit) {
                running_ = false;
            } else if (r == LoginResult::Success) {
                screen_ = Screen::Shelf;
                shelf_view_->enter();
                shelf_view_->render(*canvas_, *display_, true);
            } else {
                login_view_->render(*canvas_, *display_, false);
            }
        } else if (screen_ == Screen::Shelf) {
            BookItem chosen;
            auto act = shelf_view_->handle_event(ev, chosen);
            shelf_view_->tick(now);
            if (act == ShelfAction::Quit) {
                running_ = false;
            } else if (act == ShelfAction::NeedLogin) {
                screen_ = Screen::Login;
                login_view_->enter();
                login_view_->render(*canvas_, *display_, true);
            } else if (act == ShelfAction::OpenSearch) {
                if (!pinyin_.ready()) pinyin_.init(cfg_.data_dir);
                screen_ = Screen::Search;
                search_view_->enter(shelf_view_->books());
                search_view_->render(*canvas_, *display_, true);
            } else if (act == ShelfAction::OpenProfile) {
                screen_ = Screen::Profile;
                profile_view_->enter(shelf_view_->books());
                profile_view_->render(*canvas_, *display_, true);
            } else if (act == ShelfAction::OpenBook) {
                last_read_book_ = chosen;
                api_->touch_book_read_time(chosen.book_id);
                // Instant visual feedback before network/chapter load
                canvas_->clear(255);
                std::string msg = "正在打开《" + chosen.title + "》...";
                int mw = font_.measure_width(msg, 34);
                font_.draw_text_clipped(*canvas_, std::max(60, (canvas_->width() - mw) / 2),
                                        canvas_->height() / 2, canvas_->width() - 120, msg, 34, 0);
                display_->present(canvas_->data(), RefreshMode::QualityPartial);
                screen_ = Screen::Reader;
                reader_view_->open_book(chosen);
                reader_view_->render(*canvas_, true);
                // Pre-cache HD cover once while online so sleep wallpaper renders instantly with zero network wait
                if (!chosen.book_id.empty() && !chosen.cover_url.empty()) {
                    std::string cached = api_->cached_cover_path(chosen.book_id, true);
                    if (cached.empty() || cached.find("_hd.img") == std::string::npos) {
                        std::string hd_path;
                        api_->fetch_cover(chosen.book_id, chosen.cover_url, hd_path, true);
                    }
                }
            } else {
                shelf_view_->render(*canvas_, *display_, false);
            }
        } else if (screen_ == Screen::Search) {
            BookItem chosen;
            auto act = search_view_->handle_event(ev, chosen);
            if (act == SearchAction::Quit) {
                running_ = false;
            } else if (act == SearchAction::BackToShelf) {
                screen_ = Screen::Shelf;
                if (search_view_->shelf_modified()) shelf_view_->enter();
                else shelf_view_->resume();
                shelf_view_->render(*canvas_, *display_, true);
            } else if (act == SearchAction::OpenBook) {
                last_read_book_ = chosen;
                canvas_->clear(255);
                std::string msg = "正在打开《" + chosen.title + "》...";
                int mw = font_.measure_width(msg, 34);
                font_.draw_text_clipped(*canvas_, std::max(60, (canvas_->width() - mw) / 2),
                                        canvas_->height() / 2, canvas_->width() - 120, msg, 34, 0);
                display_->present(canvas_->data(), RefreshMode::QualityPartial);
                screen_ = Screen::Reader;
                reader_view_->open_book(chosen);
                reader_view_->render(*canvas_, true);
                // Pre-cache HD cover once while online so sleep wallpaper renders instantly with zero network wait
                if (!chosen.book_id.empty() && !chosen.cover_url.empty()) {
                    std::string cached = api_->cached_cover_path(chosen.book_id, true);
                    if (cached.empty() || cached.find("_hd.img") == std::string::npos) {
                        std::string hd_path;
                        api_->fetch_cover(chosen.book_id, chosen.cover_url, hd_path, true);
                    }
                }
            } else {
                search_view_->render(*canvas_, *display_, false);
            }
        } else if (screen_ == Screen::Profile) {
            auto act = profile_view_->handle_event(ev);
            if (act == ProfileAction::Quit) {
                running_ = false;
            } else if (act == ProfileAction::BackToShelf) {
                screen_ = Screen::Shelf;
                shelf_view_->resume();
                shelf_view_->render(*canvas_, *display_, true);
            } else if (act == ProfileAction::OpenBook) {
                BookItem chosen = profile_view_->selected_book();
                last_read_book_ = chosen;
                api_->touch_book_read_time(chosen.book_id);
                canvas_->clear(255);
                std::string msg = "正在打开《" + chosen.title + "》...";
                int mw = font_.measure_width(msg, 34);
                font_.draw_text_clipped(*canvas_, std::max(60, (canvas_->width() - mw) / 2),
                                        canvas_->height() / 2, canvas_->width() - 120, msg, 34, 0);
                display_->present(canvas_->data(), RefreshMode::QualityPartial);
                screen_ = Screen::Reader;
                reader_view_->open_book(chosen);
                reader_view_->render(*canvas_, true);
                if (!chosen.book_id.empty() && !chosen.cover_url.empty()) {
                    std::string cached = api_->cached_cover_path(chosen.book_id, true);
                    if (cached.empty() || cached.find("_hd.img") == std::string::npos) {
                        std::string hd_path;
                        api_->fetch_cover(chosen.book_id, chosen.cover_url, hd_path, true);
                    }
                }
            } else if (act == ProfileAction::Logout) {
                if (download_mgr_) download_mgr_->cancel_all();
                auth_->logout();
                api_->clear_runtime_cache();
                shelf_view_->clear_state();
                last_read_book_ = BookItem{};
                screen_ = Screen::Login;
                login_view_->enter();
                login_view_->render(*canvas_, *display_, true);
            } else {
                profile_view_->render(*canvas_, *display_, false);
            }
        } else if (screen_ == Screen::Reader) {
            auto act = reader_view_->handle_event(ev);
            reader_view_->tick(now);
            if (act == ReaderAction::Quit) {
                running_ = false;
            } else if (act == ReaderAction::BackToShelf) {
                screen_ = Screen::Shelf;
                shelf_view_->bump_book_to_top(last_read_book_.book_id);
                shelf_view_->render(*canvas_, *display_, true);
            } else {
                reader_view_->render(*canvas_, false);
            }
        }
    }

    if (screen_ == Screen::Reader) {
        reader_view_->close_book();
    }
    if (download_mgr_) {
        download_mgr_->stop();
    }
    input_->shutdown();
    display_->shutdown();
    log_info("App", "Exited cleanly");
    return 0;
}

void App::enter_lock_screen() {
    locked_ = true;
    int64_t now = static_cast<int64_t>(std::time(nullptr));

#ifndef TARGET_KINDLE
    saved_frontlight_ = display_->get_frontlight();
    if (saved_frontlight_ > 0) display_->set_frontlight(0);
#endif

    const int W = canvas_->width();
    const int H = canvas_->height();

    // Pass 1: Pure-white GC16 full flash to completely erase previous book text capsules
    // (eliminates the semi-transparent text bleed-through ghosting on E-Ink lock screen!)
    canvas_->clear(255);
    display_->present(canvas_->data(), RefreshMode::FullFlash);

    BookItem book;
    if (screen_ == Screen::Reader && !reader_view_->current_book().book_id.empty()) {
        book = reader_view_->current_book();
    } else if (!last_read_book_.book_id.empty()) {
        book = last_read_book_;
    } else if (shelf_view_ && !shelf_view_->books().empty()) {
        book = shelf_view_->books().front();
    }

    bool drew_cover = false;
    if (!book.book_id.empty()) {
        // Local cache ONLY during suspend (zero network stall while Wi-Fi is powering down!)
        std::string cover_path = api_->cached_cover_path(book.book_id, true);
        GrayImage gi;
        if (!cover_path.empty() && load_eink_image(cover_path, W, H, gi, ImageFitMode::Cover)) {
            canvas_->blit_gray(0, 0, gi.width, gi.height, gi.pixels.data());
            drew_cover = true;
        }
    }

    if (!drew_cover) {
        // Minimalist typographic cover wallpaper when no cover image is available
        canvas_->stroke_rect(64, 64, W - 128, H - 128, 3, 0);
        canvas_->stroke_rect(76, 76, W - 152, H - 152, 1, 80);
        std::string title = !book.title.empty() ? book.title : "微信读书";
        int tw = font_.measure_width(title, 52);
        font_.draw_text_clipped(*canvas_, std::max(100, (W - tw) / 2), H / 2 - 40, W - 200, title, 52, 0);
        if (!book.author.empty()) {
            int aw = font_.measure_width(book.author, 32);
            font_.draw_text_clipped(*canvas_, std::max(100, (W - aw) / 2), H / 2 + 40, W - 200, book.author, 32, 50);
        }
    }

    // Pass 2: Crisp GC16 full flash of the cover wallpaper
    display_->present(canvas_->data(), RefreshMode::FullFlash);

    // Sync reading progress & pause timer AFTER the wallpaper is already displayed
    sync_->on_sleep(now);
    log_info("App", "Entered book-cover deep sleep for: " + book.title);
}

void App::exit_lock_screen() {
    locked_ = false;
    int64_t now = static_cast<int64_t>(std::time(nullptr));

#ifdef TARGET_KINDLE
    // Brief settle delay so EPDC/HWTCON controller finishes hardware resume before first flash
    ::usleep(150000);
#else
    if (saved_frontlight_ > 0) {
        display_->set_frontlight(saved_frontlight_);
    }
#endif

    // Full clean redraw of active screen FIRST (instant wake-up, zero network wait!)
    if (screen_ == Screen::Reader) {
        reader_view_->render(*canvas_, true);
    } else if (screen_ == Screen::Shelf) {
        shelf_view_->render(*canvas_, *display_, true);
    } else if (screen_ == Screen::Search) {
        search_view_->render(*canvas_, *display_, true);
    } else if (screen_ == Screen::Profile) {
        profile_view_->render(*canvas_, *display_, true);
    } else {
        login_view_->render(*canvas_, *display_, true);
    }

    sync_->on_wake(now);
    log_info("App", "Woke up from deep sleep");
}

} // namespace wr
