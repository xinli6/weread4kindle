#include "core/config.hpp"
#include "core/log.hpp"
#include "render/paginator.hpp"
#include "weread/api.hpp"
#include "weread/auth.hpp"
#include "weread/http_client.hpp"
#include "weread/sync.hpp"
#include <cstdio>
#include <ctime>
#include <iostream>
#include <string>
#include <unistd.h>

// Host CLI tool for verifying WeRead login, bookshelf, chapters, and reading progress/time sync on macOS/Linux.
int main(int argc, char** argv) {
    wr::set_log_level(wr::LogLevel::Info);
    wr::AppConfig cfg;
    cfg.load();
    wr::HttpClient http;
    wr::AuthService auth(http, cfg);
    wr::WeReadApi api(http, cfg);
    wr::SyncService sync(http, cfg);

    std::string cmd = (argc >= 2) ? argv[1] : "help";
    if (cmd == "login") {
        wr::QrLoginSession sess;
        std::string err;
        if (!auth.start_qr_login(sess, &err)) {
            std::cerr << "Failed to start QR login: " << err << "\n";
            return 1;
        }
        std::cout << "Open/scan this URL in WeChat:\n  " << sess.qr_url << "\nWaiting for confirmation...\n";
        for (int i = 0; i < 90; ++i) {
            std::string msg;
            auto st = auth.poll_qr_login(sess, &msg);
            if (st == wr::LoginPollState::Confirmed) {
                std::cout << "Login confirmed! Cookies saved to " << cfg.cookies_file() << "\n";
                return 0;
            }
            if (st == wr::LoginPollState::Expired) {
                std::cerr << "QR expired.\n";
                return 1;
            }
            ::sleep(2);
        }
        std::cerr << "Timed out waiting for login.\n";
        return 1;
    }

    if (cmd == "shelf") {
        if (!auth.restore_session()) {
            std::cerr << "Not logged in. Run './weread_cli login' or set cookie_override in data/config.json.\n";
            return 1;
        }
        std::vector<wr::BookItem> books;
        std::string err;
        if (!api.fetch_bookshelf(books, &err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        for (size_t i = 0; i < books.size(); ++i) {
            std::cout << "[" << i << "] " << books[i].book_id << " | " << books[i].title
                      << " (" << books[i].author << ") " << books[i].progress_pct << "%\n";
        }
        return 0;
    }

    if (cmd == "chapters" && argc >= 3) {
        if (!auth.restore_session()) { std::cerr << "Not logged in.\n"; return 1; }
        std::vector<wr::ChapterInfo> chs;
        std::string err;
        if (!api.fetch_chapters(argv[2], chs, &err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        for (const auto& c : chs) {
            std::cout << "idx=" << c.chapter_idx << " uid=" << c.chapter_uid << " | " << c.title << "\n";
        }
        return 0;
    }

    if (cmd == "progress" && argc >= 3) {
        if (!auth.restore_session()) { std::cerr << "Not logged in.\n"; return 1; }
        wr::BookProgress p;
        std::string err;
        if (!api.fetch_book_progress(argv[2], p, &err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        std::cout << "bookId=" << p.book_id << " chIdx=" << p.chapter_idx
                  << " chUid=" << p.chapter_uid << " offset=" << p.chapter_offset
                  << " progress=" << p.progress_pct << "% readingTime=" << p.reading_time_sec << "s\n";
        return 0;
    }

    if (cmd == "read" && argc >= 4) {
        if (!auth.restore_session()) { std::cerr << "Not logged in.\n"; return 1; }
        std::string html, err;
        if (!api.fetch_chapter_content(argv[2], std::stoi(argv[3]), "epub", html, &err)) {
            std::cerr << "Error: " << err << "\n";
            return 1;
        }
        auto paras = wr::Paginator::html_to_paragraphs(html);
        std::cout << "Decoded " << paras.size() << " paragraphs:\n";
        for (size_t i = 0; i < std::min<size_t>(paras.size(), 8); ++i) {
            std::cout << "  [" << i << "] " << paras[i] << "\n";
        }
        return 0;
    }

    std::cout << "WeRead4Kindle Protocol CLI\n"
              << "Usage:\n"
              << "  weread_cli login                   # Start QR login and save cookies\n"
              << "  weread_cli shelf                   # List bookshelf books & progress\n"
              << "  weread_cli chapters <bookId>       # List chapters for a book\n"
              << "  weread_cli read <bookId> <chUid>   # Fetch & decode a chapter\n";
    return 0;
}
