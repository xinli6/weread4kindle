#pragma once
#include "weread/api.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wr {

struct BookDownloadStatus {
    enum class State { Idle, Queued, Downloading };
    State state = State::Idle;
    int done = 0;
    int total = 0;
};

struct ActiveDownloadSummary {
    bool active = false;
    std::string book_id;
    std::string title;
    int done = 0;
    int total = 0;
    int queued_count = 0;
};

// App-wide background offline book download manager.
// Survives leaving ReaderView back to ShelfView or switching books.
class DownloadManager {
public:
    explicit DownloadManager(WeReadApi& api);
    ~DownloadManager();

    // Enqueue a book for background offline download.
    // If chapters is empty, the worker automatically fetches chapters first.
    // Returns false if the book is already downloading or queued.
    bool enqueue(const BookItem& book, std::vector<ChapterInfo> chapters = {}, bool force_refresh = false);

    // Cancel a specific book (whether actively downloading or waiting in queue).
    void cancel_book(const std::string& book_id);

    // Cancel active download and clear pending queue (e.g., on logout).
    void cancel_all();

    // Stop worker thread cleanly (called on App shutdown).
    void stop();

    BookDownloadStatus status_for(const std::string& book_id) const;
    ActiveDownloadSummary active_summary() const;
    bool has_pending_work() const;

    // Pop one completion/failure/cancel notification for UI toast & badge refresh.
    bool pop_notice(std::string& out_book_id, std::string& out_msg);

private:
    struct Job {
        BookItem book;
        std::vector<ChapterInfo> chapters;
        bool force_refresh = false;
    };

    void worker_loop();

    WeReadApi& api_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Job> queue_;
    std::deque<std::pair<std::string, std::string>> notices_;

    bool stop_requested_ = false;
    bool active_ = false;
    bool cancel_current_ = false;
    std::string active_book_id_;
    std::string active_title_;
    int active_done_ = 0;
    int active_total_ = 0;

    std::thread worker_;
};

} // namespace wr
