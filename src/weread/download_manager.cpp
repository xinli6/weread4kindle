#include "weread/download_manager.hpp"
#include "core/log.hpp"

namespace wr {

DownloadManager::DownloadManager(WeReadApi& api)
    : api_(api) {
    worker_ = std::thread(&DownloadManager::worker_loop, this);
}

DownloadManager::~DownloadManager() {
    stop();
}

bool DownloadManager::enqueue(const BookItem& book, std::vector<ChapterInfo> chapters, bool force_refresh) {
    if (book.book_id.empty()) return false;
    std::lock_guard<std::mutex> lk(mu_);
    if (stop_requested_) return false;
    if (active_ && active_book_id_ == book.book_id && !cancel_current_) {
        return false;
    }
    for (const auto& j : queue_) {
        if (j.book.book_id == book.book_id) return false;
    }
    Job job;
    job.book = book;
    job.chapters = std::move(chapters);
    job.force_refresh = force_refresh;
    queue_.push_back(std::move(job));
    cv_.notify_one();
    log_info("DownloadMgr", "Enqueued offline download: " + book.title + " (" + book.book_id + ")");
    return true;
}

void DownloadManager::cancel_book(const std::string& book_id) {
    if (book_id.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (active_ && active_book_id_ == book_id) {
        cancel_current_ = true;
    }
    for (auto it = queue_.begin(); it != queue_.end(); ) {
        if (it->book.book_id == book_id) {
            std::string msg = "已取消《" + it->book.title + "》排队下载";
            notices_.push_back({it->book.book_id, std::move(msg)});
            it = queue_.erase(it);
        } else {
            ++it;
        }
    }
}

void DownloadManager::cancel_all() {
    std::lock_guard<std::mutex> lk(mu_);
    if (active_) cancel_current_ = true;
    queue_.clear();
}

void DownloadManager::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_requested_) return;
        stop_requested_ = true;
        cancel_current_ = true;
        queue_.clear();
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
}

BookDownloadStatus DownloadManager::status_for(const std::string& book_id) const {
    BookDownloadStatus st;
    if (book_id.empty()) return st;
    std::lock_guard<std::mutex> lk(mu_);
    if (active_ && active_book_id_ == book_id) {
        st.state = BookDownloadStatus::State::Downloading;
        st.done = active_done_;
        st.total = active_total_;
        return st;
    }
    for (const auto& j : queue_) {
        if (j.book.book_id == book_id) {
            st.state = BookDownloadStatus::State::Queued;
            st.done = 0;
            st.total = static_cast<int>(j.chapters.size());
            return st;
        }
    }
    return st;
}

ActiveDownloadSummary DownloadManager::active_summary() const {
    ActiveDownloadSummary s;
    std::lock_guard<std::mutex> lk(mu_);
    s.active = active_;
    s.book_id = active_book_id_;
    s.title = active_title_;
    s.done = active_done_;
    s.total = active_total_;
    s.queued_count = static_cast<int>(queue_.size());
    return s;
}

bool DownloadManager::has_pending_work() const {
    std::lock_guard<std::mutex> lk(mu_);
    return active_ || !queue_.empty();
}

bool DownloadManager::pop_notice(std::string& out_book_id, std::string& out_msg) {
    std::lock_guard<std::mutex> lk(mu_);
    if (notices_.empty()) return false;
    out_book_id = std::move(notices_.front().first);
    out_msg = std::move(notices_.front().second);
    notices_.pop_front();
    return true;
}

void DownloadManager::worker_loop() {
    while (true) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]() { return stop_requested_ || !queue_.empty(); });
            if (stop_requested_) break;
            job = std::move(queue_.front());
            queue_.pop_front();
            active_ = true;
            cancel_current_ = false;
            active_book_id_ = job.book.book_id;
            active_title_ = job.book.title;
            active_done_ = 0;
            active_total_ = static_cast<int>(job.chapters.size());
        }

        // If started from Shelf without opening the book, fetch chapter list first
        std::string ch_err;
        if (job.chapters.empty()) {
            api_.fetch_chapters(job.book.book_id, job.chapters, &ch_err);
            std::lock_guard<std::mutex> lk(mu_);
            active_total_ = static_cast<int>(job.chapters.size());
        }

        // Also cache HD cover in background so offline lock screen & detail view look crisp
        if (!job.book.cover_url.empty()) {
            std::string dummy;
            api_.fetch_cover(job.book.book_id, job.book.cover_url, dummy, true);
        }

        std::string notice_msg;
        bool was_cancelled = false;
        if (job.chapters.empty()) {
            notice_msg = "《" + job.book.title + "》目录获取失败，无法离线";
        } else {
            int total = static_cast<int>(job.chapters.size());
            int succeeded = api_.download_full_book(
                job.book,
                job.chapters,
                [this](int done, int tot, const std::string&) {
                    std::lock_guard<std::mutex> lk(mu_);
                    active_done_ = done;
                    active_total_ = tot;
                    return !cancel_current_ && !stop_requested_;
                },
                job.force_refresh);

            {
                std::lock_guard<std::mutex> lk(mu_);
                was_cancelled = cancel_current_ || stop_requested_;
            }

            if (was_cancelled) {
                notice_msg = "已取消《" + job.book.title + "》离线下载";
            } else if (succeeded >= total) {
                notice_msg = "《" + job.book.title + "》离线下载完成";
            } else {
                notice_msg = "《" + job.book.title + "》已缓存 " + std::to_string(succeeded) + "/" +
                             std::to_string(total) + " 章（触发限流或断网，稍后可续下）";
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            bool shutting_down = stop_requested_;
            active_ = false;
            cancel_current_ = false;
            active_book_id_.clear();
            active_title_.clear();
            active_done_ = 0;
            active_total_ = 0;
            if (!shutting_down && !notice_msg.empty()) {
                notices_.push_back({job.book.book_id, std::move(notice_msg)});
            }
        }
    }
}

} // namespace wr
