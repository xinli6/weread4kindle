#include "weread/sync.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "weread/crypto.hpp"
#include <algorithm>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>

namespace wr {

SyncService::SyncService(HttpClient& http, const AppConfig& cfg)
    : http_(http), cfg_(cfg) {
    load_queue();
}

void SyncService::start_reading(const std::string& book_id, int chapter_uid, int chapter_idx,
                                int chapter_offset, int progress_pct, const std::string& summary) {
    int64_t now = static_cast<int64_t>(std::time(nullptr));
    book_id_ = book_id;
    chapter_uid_ = chapter_uid;
    chapter_idx_ = chapter_idx;
    chapter_offset_ = chapter_offset;
    progress_pct_ = progress_pct;
    summary_ = summary;
    active_ = true;
    sleeping_ = false;
    last_tick_sec_ = now;
    last_activity_sec_ = now;
    last_sync_sec_ = now;
    pending_read_sec_ = 0;
    total_session_sec_ = 0;
}

void SyncService::update_position(int chapter_uid, int chapter_idx, int chapter_offset,
                                  int progress_pct, const std::string& summary) {
    chapter_uid_ = chapter_uid;
    chapter_idx_ = chapter_idx;
    chapter_offset_ = chapter_offset;
    progress_pct_ = progress_pct;
    if (!summary.empty()) summary_ = summary;
    on_user_activity(static_cast<int64_t>(std::time(nullptr)));
}

void SyncService::on_user_activity(int64_t now_epoch_sec) {
    last_activity_sec_ = now_epoch_sec;
}

void SyncService::on_sleep(int64_t now_epoch_sec) {
    if (!active_) return;
    tick(now_epoch_sec);
    sync_now(now_epoch_sec);
    sleeping_ = true;
    log_info("Sync", "Device sleeping: paused reading timer and flushed progress");
}

void SyncService::on_wake(int64_t now_epoch_sec) {
    sleeping_ = false;
    last_tick_sec_ = now_epoch_sec;
    last_activity_sec_ = now_epoch_sec;
    // Do NOT block wake-up on synchronous HTTP while Wi-Fi is still reconnecting;
    // offline_queue_ will be flushed automatically on the next sync tick.
}

void SyncService::tick(int64_t now_epoch_sec) {
    if (!active_ || sleeping_) return;
    if (last_tick_sec_ == 0) { last_tick_sec_ = now_epoch_sec; return; }

    int64_t dt = now_epoch_sec - last_tick_sec_;
    last_tick_sec_ = now_epoch_sec;
    if (dt <= 0 || dt > 15) {
        // Guard against clock jump after Kindle suspend
        return;
    }

    // Only count active reading time while user is not idle
    if (now_epoch_sec - last_activity_sec_ <= cfg_.idle_timeout_sec) {
        pending_read_sec_ += static_cast<int>(dt);
        total_session_sec_ += static_cast<int>(dt);
    }

    if (now_epoch_sec - last_sync_sec_ >= cfg_.sync_interval_sec && pending_read_sec_ >= 5) {
        sync_now(now_epoch_sec);
    }
}

bool SyncService::sync_now(int64_t now_epoch_sec) {
    if (!active_ || book_id_.empty()) return false;
    last_sync_sec_ = now_epoch_sec;

    // First try flushing any previously queued offline records
    flush_offline_queue();

    SyncRecord rec;
    rec.book_id = book_id_;
    rec.chapter_uid = chapter_uid_;
    rec.chapter_idx = chapter_idx_;
    rec.chapter_offset = chapter_offset_;
    rec.progress_pct = progress_pct_;
    rec.reading_time_delta_sec = std::min(pending_read_sec_, 60);
    rec.timestamp = now_epoch_sec;
    rec.summary = summary_;

    int consumed = rec.reading_time_delta_sec;
    if (send_record(rec)) {
        pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
        last_status_ = "已同步";
        return true;
    }

    // Offline / Wi-Fi waking up: queue record so reading duration is never lost
    if (rec.reading_time_delta_sec > 0 || rec.chapter_uid > 0) {
        offline_queue_.push_back(rec);
        pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
        save_queue();
        last_status_ = "离线待同步(" + std::to_string(offline_queue_.size()) + ")";
    }
    return false;
}

int SyncService::flush_offline_queue() {
    if (offline_queue_.empty()) return 0;
    int sent = 0;
    std::vector<SyncRecord> remaining;
    bool failed = false;
    for (const auto& rec : offline_queue_) {
        if (!failed && send_record(rec)) {
            ++sent;
        } else {
            failed = true;
            remaining.push_back(rec);
        }
    }
    offline_queue_ = std::move(remaining);
    save_queue();
    if (sent > 0) {
        log_info("Sync", "Flushed " + std::to_string(sent) + " queued offline sync records");
    }
    return sent;
}

bool SyncService::get_queued_position(const std::string& book_id, int& out_chapter_uid,
                                      int& out_chapter_offset, int& out_progress_pct) const {
    for (auto it = offline_queue_.rbegin(); it != offline_queue_.rend(); ++it) {
        if (it->book_id == book_id && it->chapter_uid > 0) {
            out_chapter_uid = it->chapter_uid;
            out_chapter_offset = it->chapter_offset;
            out_progress_pct = it->progress_pct;
            return true;
        }
    }
    return false;
}

bool SyncService::send_record(const SyncRecord& rec) {
    static const std::string kUA =
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
    std::string app_id = weread_web_app_id(kUA);
    std::string b = weread_hash_id(rec.book_id);
    std::string c = weread_hash_id(std::to_string(rec.chapter_uid));
    std::string ps = weread_hash_id(std::to_string(rec.timestamp > 30 ? rec.timestamp - 30 : rec.timestamp));
    std::string pc = weread_hash_id(std::to_string(rec.timestamp));
    int64_t ts = rec.timestamp * 1000LL;
    int rn = static_cast<int>((static_cast<uint64_t>(rec.timestamp) * 2654435761ULL) % 1000ULL);
    int rt = std::max(1, rec.reading_time_delta_sec);

    // Strip internal inline-bold control markers (\x01, \x02) from summary snippet
    std::string clean_sm;
    clean_sm.reserve(rec.summary.size());
    for (char ch : rec.summary) {
        if (ch != '\x01' && ch != '\x02') clean_sm.push_back(ch);
    }

    // WeRead /web/book/read requires both sg = sha256(ts + rn + salt) and s = cal_hash(sorted_query)
    std::string sg = sha256_hex(std::to_string(ts) + std::to_string(rn) + "e5649925");

    std::map<std::string, std::string> sign_map = {
        {"appId", app_id},
        {"b", b},
        {"c", c},
        {"ci", std::to_string(rec.chapter_idx)},
        {"co", std::to_string(rec.chapter_offset)},
        {"ct", std::to_string(rec.timestamp)},
        {"pc", pc},
        {"pr", std::to_string(rec.progress_pct)},
        {"ps", ps},
        {"rn", std::to_string(rn)},
        {"rt", std::to_string(rt)},
        {"sg", sg},
        {"sm", clean_sm},
        {"ts", std::to_string(ts)}
    };
    std::string s = weread_cal_hash(weread_sorted_query(sign_map));

    Json body = Json::object();
    body["appId"] = app_id;
    body["b"] = b;
    body["c"] = c;
    body["ci"] = rec.chapter_idx;
    body["co"] = rec.chapter_offset;
    body["ct"] = rec.timestamp;
    body["pc"] = pc;
    body["pr"] = rec.progress_pct;
    body["ps"] = ps;
    body["rn"] = rn;
    body["rt"] = rt;
    body["s"] = s;
    body["sg"] = sg;
    body["sm"] = clean_sm;
    body["ts"] = ts;

    std::string payload = body.dump();
    auto r = http_.post_json("https://weread.qq.com/web/book/read", payload);
    if (!r.ok()) {
        log_warn("Sync", "POST /web/book/read failed: " + r.error + " http=" + std::to_string(r.status_code));
        return false;
    }

    Json resp;
    if (Json::parse(r.body, resp) && resp.is_object()) {
        int errc = resp["errCode"].as_int(resp["errcode"].as_int(0));
        if (errc == -2012) {
            auto rr = http_.post_json("https://weread.qq.com/web/login/renewal", R"({"rq":"%2Fweb%2Fshelf"})");
            if (rr.ok()) {
                http_.save_cookies(cfg_.cookies_file());
                r = http_.post_json("https://weread.qq.com/web/book/read", payload);
                if (!r.ok() || !Json::parse(r.body, resp) || !resp.is_object()) return false;
            }
        }
        if (resp["succ"].as_int(0) == 1) {
            log_info("Sync", "Synced book=" + rec.book_id + " ch=" + std::to_string(rec.chapter_idx) +
                     " offset=" + std::to_string(rec.chapter_offset) +
                     " rt=" + std::to_string(rt) + "s synckey=" + std::to_string(resp["synckey"].as_int64(0)));
            return true;
        }
        log_warn("Sync", "WeRead /web/book/read rejected: " + r.body);
    }
    return false;
}

void SyncService::load_queue() {
    std::ifstream ifs(cfg_.sync_queue_file());
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_array()) return;
    offline_queue_.clear();
    for (const auto& item : j.as_array()) {
        SyncRecord rec;
        rec.book_id = item["book_id"].as_string();
        rec.chapter_uid = item["chapter_uid"].as_int(0);
        rec.chapter_idx = item["chapter_idx"].as_int(0);
        rec.chapter_offset = item["chapter_offset"].as_int(0);
        rec.progress_pct = item["progress_pct"].as_int(0);
        rec.reading_time_delta_sec = item["rt"].as_int(0);
        rec.timestamp = item["ts"].as_int64(0);
        rec.summary = item["summary"].as_string();
        if (!rec.book_id.empty()) offline_queue_.push_back(std::move(rec));
    }
}

void SyncService::save_queue() const {
    Json arr = Json::array();
    for (const auto& rec : offline_queue_) {
        Json item = Json::object();
        item["book_id"] = rec.book_id;
        item["chapter_uid"] = rec.chapter_uid;
        item["chapter_idx"] = rec.chapter_idx;
        item["chapter_offset"] = rec.chapter_offset;
        item["progress_pct"] = rec.progress_pct;
        item["rt"] = rec.reading_time_delta_sec;
        item["ts"] = rec.timestamp;
        item["summary"] = rec.summary;
        arr.push_back(std::move(item));
    }
    std::ofstream ofs(cfg_.sync_queue_file());
    if (ofs.is_open()) ofs << arr.dump(2) << "\n";
}

} // namespace wr
