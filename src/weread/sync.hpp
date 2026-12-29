#pragma once
#include "core/config.hpp"
#include "weread/http_client.hpp"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wr {

struct SyncRecord {
    std::string book_id;
    int chapter_uid = 0;
    int chapter_idx = 0;
    int chapter_offset = 0;
    int progress_pct = 0;
    int reading_time_delta_sec = 0;
    int64_t timestamp = 0;
    std::string summary;
};

class SyncService {
public:
    SyncService(HttpClient& http, const AppConfig& cfg);

    // Reading session lifecycle
    void start_reading(const std::string& book_id, int chapter_uid, int chapter_idx,
                       int chapter_offset, int progress_pct, const std::string& summary);
    void update_position(int chapter_uid, int chapter_idx, int chapter_offset,
                         int progress_pct, const std::string& summary);

    // Call periodically (e.g., every 1s in main loop) to accumulate active reading time
    // and trigger periodic syncs.
    void tick(int64_t now_epoch_sec);

    void on_user_activity(int64_t now_epoch_sec);
    void on_sleep(int64_t now_epoch_sec);
    void on_wake(int64_t now_epoch_sec);

    // Force immediate sync (e.g., chapter change, exit book, manual sync button)
    bool sync_now(int64_t now_epoch_sec);
    // Non-blocking 35s-paced replay of 1 compacted offline record when online.
    // Safe to call from App main loop on any screen (Shelf, Reader, Wake +4s, etc.).
    int flush_offline_queue(int64_t now_epoch_sec = 0);

    int total_session_seconds() const { return total_session_sec_; }
    int pending_queue_size() const { return static_cast<int>(offline_queue_.size()); }
    int pending_queue_seconds() const;
    const std::string& last_sync_status() const { return last_status_; }
    bool get_queued_position(const std::string& book_id, int& out_chapter_uid,
                             int& out_chapter_offset, int& out_progress_pct) const;

private:
    bool send_record(const SyncRecord& rec, bool use_current_time, bool& out_network_error);
    std::string ensure_reader_psvts(const std::string& book_id, int64_t fallback_ts);
    void compact_queue();
    void load_queue();
    void save_queue() const;

    HttpClient& http_;
    const AppConfig& cfg_;
    std::map<std::string, std::string> psvts_cache_;

    bool active_ = false;
    bool sleeping_ = false;
    std::string book_id_;
    int chapter_uid_ = 0;
    int chapter_idx_ = 0;
    int chapter_offset_ = 0;
    int progress_pct_ = 0;
    std::string summary_;

    int64_t last_tick_sec_ = 0;
    int64_t last_activity_sec_ = 0;
    int64_t last_sync_sec_ = 0;
    int64_t last_send_sec_ = 0;
    int64_t wake_defer_until_ = 0;
    int pending_read_sec_ = 0;
    int total_session_sec_ = 0;

    std::vector<SyncRecord> offline_queue_;
    std::string last_status_ = "未同步";
};

} // namespace wr
