#include "weread/sync.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "weread/crypto.hpp"
#include <algorithm>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <unistd.h>

namespace wr {

SyncService::SyncService(HttpClient& http, const AppConfig& cfg)
    : http_(http), cfg_(cfg) {
    load_queue();
    compact_queue();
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
    // Wait 4s after wake so Wi-Fi finishes reconnecting before auto-flushing offline queue
    wake_defer_until_ = now_epoch_sec + 4;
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

int SyncService::pending_queue_seconds() const {
    int total = 0;
    for (const auto& r : offline_queue_) total += std::max(0, r.reading_time_delta_sec);
    return total;
}

void SyncService::compact_queue() {
    if (offline_queue_.size() <= 1) return;
    // Merge fragmented same-book records (e.g. 3s, 5s, 12s) into clean <=60s chunks,
    // keeping the latest chapter/offset/progress/summary for each chunk.
    std::vector<SyncRecord> out;
    for (const auto& rec : offline_queue_) {
        if (rec.book_id.empty()) continue;
        if (rec.reading_time_delta_sec <= 0 && rec.chapter_uid <= 0) continue;
        if (!out.empty() && out.back().book_id == rec.book_id &&
            out.back().reading_time_delta_sec + rec.reading_time_delta_sec <= 60) {
            out.back().reading_time_delta_sec += std::max(0, rec.reading_time_delta_sec);
            if (rec.chapter_uid > 0) {
                out.back().chapter_uid = rec.chapter_uid;
                out.back().chapter_idx = rec.chapter_idx;
                out.back().chapter_offset = rec.chapter_offset;
                out.back().progress_pct = rec.progress_pct;
            }
            if (!rec.summary.empty()) out.back().summary = rec.summary;
            if (rec.timestamp > out.back().timestamp) out.back().timestamp = rec.timestamp;
        } else {
            out.push_back(rec);
        }
    }
    if (out.size() != offline_queue_.size()) {
        offline_queue_ = std::move(out);
        save_queue();
    }
}

bool SyncService::sync_now(int64_t now_epoch_sec) {
    if (!active_ || book_id_.empty()) return false;
    last_sync_sec_ = now_epoch_sec;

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

    // Respect WeRead's >=35s server deduplication window: if another /web/book/read was sent
    // within the last 35s, queue this record cleanly instead of risking server swallowing it!
    if (last_send_sec_ > 0 && (now_epoch_sec - last_send_sec_) < 35) {
        if (rec.reading_time_delta_sec > 0 || rec.chapter_uid > 0) {
            offline_queue_.push_back(rec);
            compact_queue();
            pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
            save_queue();
            last_status_ = "待补传(" + std::to_string(offline_queue_.size()) + ")";
        }
        return false;
    }

    bool net_err = false;
    if (send_record(rec, false, net_err)) {
        last_send_sec_ = now_epoch_sec;
        pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
        last_status_ = offline_queue_.empty()
            ? "已同步"
            : ("已同步(待补传" + std::to_string(offline_queue_.size()) + ")");
        return true;
    }

    // Queue ONLY on network/offline failure (never re-queue a permanently rejected record)
    if (net_err && (rec.reading_time_delta_sec > 0 || rec.chapter_uid > 0)) {
        offline_queue_.push_back(rec);
        compact_queue();
        if (offline_queue_.size() > 180) {
            offline_queue_.erase(offline_queue_.begin());
        }
        pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
        save_queue();
        last_status_ = "离线待同步(" + std::to_string(offline_queue_.size()) + ")";
    } else if (!net_err) {
        pending_read_sec_ = std::max(0, pending_read_sec_ - consumed);
        last_status_ = "同步跳过";
    }
    return false;
}

int SyncService::flush_offline_queue(int64_t now_epoch_sec) {
    if (offline_queue_.empty() || sleeping_) return 0;
    if (now_epoch_sec <= 0) now_epoch_sec = static_cast<int64_t>(std::time(nullptr));
    if (now_epoch_sec < wake_defer_until_) return 0;
    // Enforce >=35s spacing between ANY two /web/book/read requests so WeRead credits 100% of rt!
    if (last_send_sec_ > 0 && (now_epoch_sec - last_send_sec_) < 35) return 0;
    if (!http_.has_network_route()) return 0;

    compact_queue();

    // Drop any ancient records older than 7 days or empty 0s junk before sending
    bool modified = false;
    while (!offline_queue_.empty()) {
        const auto& front = offline_queue_.front();
        if ((front.timestamp > 0 && (now_epoch_sec - front.timestamp) > 7 * 86400) ||
            (front.reading_time_delta_sec <= 0 && front.chapter_uid <= 0)) {
            offline_queue_.erase(offline_queue_.begin());
            modified = true;
            continue;
        }
        break;
    }
    if (offline_queue_.empty()) {
        if (modified) save_queue();
        return 0;
    }

    // Send 1 compacted <=60s record with fresh timestamp; on server rejection drop it cleanly
    int sent = 0;
    int dropped = 0;
    while (!offline_queue_.empty()) {
        SyncRecord rec = offline_queue_.front();
        bool net_err = false;
        if (send_record(rec, true, net_err)) {
            last_send_sec_ = now_epoch_sec;
            offline_queue_.erase(offline_queue_.begin());
            ++sent;
            modified = true;
            break; // Strictly 1 record per 35s window!
        } else if (net_err) {
            // Wi-Fi hiccup: keep in queue and retry after 35s
            last_send_sec_ = now_epoch_sec;
            break;
        } else {
            // Server explicitly rejected this record ({}): drop so it never blocks subsequent records
            offline_queue_.erase(offline_queue_.begin());
            ++dropped;
            modified = true;
            log_warn("Sync", "Dropped rejected offline sync record for book=" + rec.book_id +
                             " ch=" + std::to_string(rec.chapter_idx));
        }
    }

    if (modified) {
        save_queue();
        if (sent > 0 || dropped > 0) {
            log_info("Sync", "Offline queue tick: sent=" + std::to_string(sent) +
                             " dropped=" + std::to_string(dropped) +
                             " remaining=" + std::to_string(offline_queue_.size()));
        }
        if (offline_queue_.empty() && sent > 0) {
            last_status_ = "已同步";
        } else if (!offline_queue_.empty()) {
            last_status_ = "已同步(待补传" + std::to_string(offline_queue_.size()) + ")";
        }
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

std::string SyncService::ensure_reader_psvts(const std::string& book_id, int64_t fallback_ts) {
    auto it = psvts_cache_.find(book_id);
    if (it != psvts_cache_.end() && !it->second.empty()) {
        return it->second;
    }
    // Establish a genuine WeRead web reader session once per book when online
    // (critical for fully offline-cached books that never fetched chapters over the network!).
    std::string hb = weread_hash_id(book_id);
    auto r = http_.get("https://weread.qq.com/web/reader/" + hb);
    if (r.ok()) {
        const std::string key = "\"psvts\":\"";
        size_t pos = r.body.find(key);
        if (pos != std::string::npos) {
            pos += key.size();
            size_t end = r.body.find('"', pos);
            if (end != std::string::npos) {
                std::string psvts = r.body.substr(pos, end - pos);
                if (!psvts.empty()) {
                    psvts_cache_[book_id] = psvts;
                    log_info("Sync", "Established web reader session (psvts) for book " + book_id);
                    return psvts;
                }
            }
        }
    }
    return weread_hash_id(std::to_string(fallback_ts > 30 ? fallback_ts - 30 : fallback_ts));
}

bool SyncService::send_record(const SyncRecord& rec, bool use_current_time, bool& out_network_error) {
    out_network_error = false;
    if (!http_.has_network_route()) {
        out_network_error = true;
        return false;
    }

    static const std::string kUA =
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
    int64_t eff_ts_sec = use_current_time ? static_cast<int64_t>(std::time(nullptr)) : rec.timestamp;
    std::string app_id = weread_web_app_id(kUA);
    std::string b = weread_hash_id(rec.book_id);
    std::string c = weread_hash_id(std::to_string(rec.chapter_uid));
    std::string ps = ensure_reader_psvts(rec.book_id, eff_ts_sec);
    std::string pc = weread_hash_id(std::to_string(eff_ts_sec));
    int64_t ts = eff_ts_sec * 1000LL;
    int rn = static_cast<int>((static_cast<uint64_t>(eff_ts_sec) * 2654435761ULL) % 1000ULL);
    int rt = std::clamp(rec.reading_time_delta_sec, 1, 60);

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
        {"ct", std::to_string(eff_ts_sec)},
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
    body["ct"] = eff_ts_sec;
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
        out_network_error = true;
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
                if (!r.ok()) { out_network_error = true; return false; }
                if (!Json::parse(r.body, resp) || !resp.is_object()) return false;
            } else {
                out_network_error = true;
                return false;
            }
        }
        if (resp["succ"].as_int(0) == 1) {
            int64_t sk = resp["synckey"].as_int64(0);
            if (sk == 0) {
                // Force fresh reader session handshake on next sync if server returned synckey=0
                psvts_cache_.erase(rec.book_id);
            }
            log_info("Sync", "Synced book=" + rec.book_id + " ch=" + std::to_string(rec.chapter_idx) +
                     " offset=" + std::to_string(rec.chapter_offset) +
                     " rt=" + std::to_string(rt) + "s synckey=" + std::to_string(sk));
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
