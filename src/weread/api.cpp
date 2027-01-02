#include "weread/api.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "render/paginator.hpp"
#include "weread/crypto.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <zlib.h>

namespace wr {

namespace {
bool file_nonempty(const std::string& p) {
    struct stat st{};
    return ::stat(p.c_str(), &st) == 0 && st.st_size > 0;
}
} // namespace

void sort_bookshelf(std::vector<BookItem>& books) {
    std::stable_sort(books.begin(), books.end(), [](const BookItem& a, const BookItem& b) {
        if (a.is_top != b.is_top) return a.is_top;
        if (a.is_top) {
            int64_t ka = std::max(a.read_update_time, a.pinned_at);
            int64_t kb = std::max(b.read_update_time, b.pinned_at);
            if (ka != kb) return ka > kb;
            if (a.pinned_at != b.pinned_at) return a.pinned_at > b.pinned_at;
        }
        return a.read_update_time > b.read_update_time;
    });
}

WeReadApi::WeReadApi(HttpClient& http, const AppConfig& cfg)
    : http_(http), cfg_(cfg) {}

bool WeReadApi::try_renew_session() {
    std::string old_skey = http_.get_cookie("wr_skey");
    auto r = http_.post_json("https://weread.qq.com/web/login/renewal", R"({"rq":"%2Fweb%2Fshelf"})");
    if (r.ok()) {
        std::string new_skey = http_.get_cookie("wr_skey");
        // Only persist cookies when auth tokens are intact
        if (!new_skey.empty() || !http_.get_cookie("wr_vid").empty()) {
            http_.save_cookies(cfg_.cookies_file());
        }
        if (!new_skey.empty() && new_skey != old_skey) {
            log_info("WeReadApi", "Auto-renewed WeRead session (wr_skey refreshed)");
            return true;
        }
        Json j;
        if (Json::parse(r.body, j) && j.is_object() && j["succ"].as_int(0) == 1) {
            log_info("WeReadApi", "Auto-renewed WeRead session on -2012");
            return true;
        }
        log_warn("WeReadApi", "Session renewal unexpected body: " + r.body.substr(0, 160));
        return true;
    }
    log_warn("WeReadApi", "Session renewal HTTP failed: " + std::to_string(r.status_code) + " " + r.error);
    return false;
}

std::string WeReadApi::chapter_cache_path(const std::string& book_id, int chapter_uid,
                                          const std::string& review_id) const {
    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    if (!review_id.empty()) {
        return dir + "/mp_" + md5_hex(review_id) + ".html";
    }
    return dir + "/ch_" + std::to_string(chapter_uid) + ".html";
}

std::string WeReadApi::chapters_meta_path(const std::string& book_id) const {
    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    return dir + "/chapters.json";
}

std::string WeReadApi::image_cache_path(const std::string& book_id, const std::string& url) const {
    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    return dir + "/img_" + md5_hex(url) + ".bin";
}

bool WeReadApi::is_chapter_cached(const std::string& book_id, int chapter_uid,
                                  const std::string& review_id) const {
    if (!review_id.empty()) {
        return file_nonempty(cfg_.cache_dir() + "/" + book_id + "/mp_" + md5_hex(review_id) + ".html");
    }
    return file_nonempty(cfg_.cache_dir() + "/" + book_id + "/ch_" + std::to_string(chapter_uid) + ".html");
}

int WeReadApi::count_cached_chapters(const std::string& book_id, const std::vector<ChapterInfo>& chapters) const {
    int count = 0;
    for (const auto& ch : chapters) {
        if (is_chapter_cached(book_id, ch.chapter_uid, ch.review_id)) ++count;
    }
    return count;
}

bool WeReadApi::fetch_bookshelf(std::vector<BookItem>& out, std::string* err, bool prefer_cache) {
    std::string cache_file = cfg_.data_dir + "/bookshelf_cache.json";
    std::string raw_json;
    bool from_cache = false;

    if (prefer_cache) {
        std::ifstream ifs(cache_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            raw_json = ss.str();
            from_cache = !raw_json.empty();
            if (from_cache) log_info("WeReadApi", "Fast startup: loaded bookshelf from cache");
        }
    }

    if (!from_cache) {
        auto r = http_.get("https://weread.qq.com/web/shelf/sync");
        if (r.ok()) {
            raw_json = r.body;
        } else {
            // Offline fallback: load cached bookshelf so downloaded books remain readable without Wi-Fi
            std::ifstream ifs(cache_file);
            if (ifs.is_open()) {
                std::ostringstream ss;
                ss << ifs.rdbuf();
                raw_json = ss.str();
                from_cache = !raw_json.empty();
                if (from_cache) log_info("WeReadApi", "Offline mode: loaded bookshelf from cache");
            }
            if (!from_cache) {
                if (err) *err = "Bookshelf request failed: " + (r.error.empty() ? std::to_string(r.status_code) : r.error);
                return false;
            }
        }
    }

    Json j;
    std::string jerr;
    if (!Json::parse(raw_json, j, &jerr) || !j.is_object()) {
        if (err) *err = "Invalid bookshelf JSON: " + jerr;
        return false;
    }
    if (j["errCode"].as_int(0) == -2012 || j["errcode"].as_int(0) == -2012) {
        if (!from_cache && try_renew_session()) {
            auto r = http_.get("https://weread.qq.com/web/shelf/sync");
            if (r.ok() && Json::parse(r.body, j, &jerr) && j.is_object() &&
                j["errCode"].as_int(0) != -2012 && j["errcode"].as_int(0) != -2012) {
                raw_json = r.body;
            }
        }
    }
    if (j["errCode"].as_int(0) == -2012 || j["errcode"].as_int(0) == -2012) {
        if (err) *err = "Session expired (-2012)";
        return false;
    }

    if (!from_cache) {
        std::ofstream ofs(cache_file);
        if (ofs.is_open()) ofs << raw_json;
    }

    std::unordered_map<std::string, const Json*> prog_map;
    for (const auto& p : j["bookProgress"].as_array()) {
        std::string bid = p["bookId"].as_string();
        if (!bid.empty()) prog_map[bid] = &p;
    }

    out.clear();
    for (const auto& b : j["books"].as_array()) {
        BookItem item;
        item.book_id = b["bookId"].as_string();
        item.title = b["title"].as_string();
        item.author = b["author"].as_string();
        item.cover_url = b["cover"].as_string();
        item.format = b["format"].as_string("epub");
        item.version = b["version"].as_int64(0);
        item.read_update_time = b["readUpdateTime"].as_int64(0);
        const Json& top_v = b["isTop"];
        item.is_top = top_v.is_bool() ? top_v.as_bool(false) : (top_v.as_int(0) != 0);
        if (auto it = prog_map.find(item.book_id); it != prog_map.end()) {
            const Json& p = *(it->second);
            item.progress_pct = p["progress"].as_int(0);
            item.chapter_uid = p["chapterUid"].as_int(0);
            item.chapter_idx = p["chapterIdx"].as_int(0);
            item.chapter_offset = p["chapterOffset"].as_int(0);
            item.reading_time_sec = p["readingTime"].as_int64(0);
            int64_t ut = p["updateTime"].as_int64(0);
            if (ut > item.read_update_time) item.read_update_time = ut;
        }
        if (!item.book_id.empty()) out.push_back(std::move(item));
    }

    // Merge local recent_reads.json timestamps so fast-startup cache always keeps just-read books at top
    {
        std::ifstream rifs(cfg_.data_dir + "/recent_reads.json");
        if (rifs.is_open()) {
            std::ostringstream rss;
            rss << rifs.rdbuf();
            Json rj;
            if (Json::parse(rss.str(), rj) && rj.is_object()) {
                for (auto& item : out) {
                    int64_t lts = rj[item.book_id].as_int64(0);
                    if (lts > item.read_update_time) item.read_update_time = lts;
                }
            }
        }
    }

    // Merge local pinned_books.json overrides (supports offline pin/unpin on Kindle alongside cloud isTop)
    {
        std::ifstream pifs(cfg_.data_dir + "/pinned_books.json");
        if (pifs.is_open()) {
            std::ostringstream pss;
            pss << pifs.rdbuf();
            Json pj;
            if (Json::parse(pss.str(), pj) && pj.is_object()) {
                for (auto& item : out) {
                    if (!pj.contains(item.book_id)) continue;
                    const Json& entry = pj[item.book_id];
                    if (entry.is_object()) {
                        if (entry["pinned"].is_bool()) {
                            item.is_top = entry["pinned"].as_bool(false);
                        }
                        item.pinned_at = item.is_top ? entry["ts"].as_int64(0) : 0;
                    } else if (entry.is_bool()) {
                        item.is_top = entry.as_bool(false);
                        item.pinned_at = 0;
                    }
                }
            }
        }
    }

    sort_bookshelf(out);
    log_info("WeReadApi", "Fetched bookshelf: " + std::to_string(out.size()) + " books" + (from_cache ? " (cached)" : ""));
    return true;
}

void WeReadApi::touch_book_read_time(const std::string& book_id, int64_t ts) const {
    if (book_id.empty()) return;
    if (ts <= 0) ts = static_cast<int64_t>(std::time(nullptr));
    std::string path = cfg_.data_dir + "/recent_reads.json";
    Json j = Json::object();
    std::ifstream ifs(path);
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        Json parsed;
        if (Json::parse(ss.str(), parsed) && parsed.is_object()) j = std::move(parsed);
    }
    j[book_id] = ts;
    std::ofstream ofs(path);
    if (ofs.is_open()) ofs << j.dump();
}

bool WeReadApi::set_book_pinned(const std::string& book_id, bool pinned, int64_t ts) const {
    if (book_id.empty()) return false;
    if (ts <= 0) ts = static_cast<int64_t>(std::time(nullptr));
    std::string path = cfg_.data_dir + "/pinned_books.json";
    Json j = Json::object();
    std::ifstream ifs(path);
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        Json parsed;
        if (Json::parse(ss.str(), parsed) && parsed.is_object()) j = std::move(parsed);
    }
    Json entry = Json::object();
    entry["pinned"] = pinned;
    entry["ts"] = pinned ? ts : static_cast<int64_t>(0);
    j[book_id] = std::move(entry);
    std::ofstream ofs(path);
    if (!ofs.is_open()) return false;
    ofs << j.dump();
    log_info("WeReadApi", std::string(pinned ? "Pinned" : "Unpinned") + " book " + book_id);
    return ofs.good();
}

bool WeReadApi::fetch_mp_articles(const std::string& book_id, std::vector<ChapterInfo>& out, std::string* err) {
    std::string meta_file = chapters_meta_path(book_id);
    out.clear();

    auto parse_reviews = [&](const Json& j, std::vector<ChapterInfo>& dst) {
        auto push_one = [&](const Json& item) {
            if (!item.is_object()) return;
            const Json& rev = item["review"].is_object() ? item["review"] : item;
            std::string rid = item["reviewId"].as_string();
            if (rid.empty()) rid = rev["reviewId"].as_string();
            const Json& mp = rev["mpInfo"].is_object() ? rev["mpInfo"] : item["mpInfo"];
            std::string title = mp.is_object() ? mp["title"].as_string() : "";
            if (title.empty()) title = rev["title"].as_string();
            if (title.empty()) title = item["title"].as_string();
            if (rid.empty() || title.empty()) return;
            for (const auto& existing : dst) {
                if (existing.review_id == rid) return;
            }
            ChapterInfo ci;
            ci.chapter_uid = static_cast<int>(dst.size()) + 1;
            ci.chapter_idx = ci.chapter_uid;
            ci.title = std::move(title);
            ci.level = 1;
            ci.review_id = std::move(rid);
            dst.push_back(std::move(ci));
        };

        auto parse_entry = [&](const Json& entry) {
            if (!entry.is_object()) return;
            // /web/mp/articles groups each day's push under entry["subReviews"]!
            if (entry["subReviews"].is_array()) {
                for (const auto& sub : entry["subReviews"].as_array()) push_one(sub);
            }
            push_one(entry);
        };

        if (j["reviews"].is_array()) {
            for (const auto& it : j["reviews"].as_array()) parse_entry(it);
        }
        if (j["data"].is_object() && j["data"]["reviews"].is_array()) {
            for (const auto& it : j["data"]["reviews"].as_array()) parse_entry(it);
        }
        if (j["articles"].is_array()) {
            for (const auto& it : j["articles"].as_array()) parse_entry(it);
        }
        if (j["mpReader"].is_object() && j["mpReader"]["articles"].is_array()) {
            for (const auto& it : j["mpReader"]["articles"].as_array()) parse_entry(it);
        }
        if (j["review"].is_object()) {
            parse_entry(j["review"]);
        }
        // /web/mp/cover returns top-level {bookId, reviewId, title, ...}
        parse_entry(j);
    };

    bool session_expired = false;
    std::string last_diag;
    auto fetch_json_with_renew = [&](const std::string& url, Json& parsed,
                                     const std::map<std::string, std::string>& extra_hdrs = {}) -> bool {
        auto r = http_.get(url, extra_hdrs);
        auto ok_parse = [&](const HttpResponse& resp) -> bool {
            if (!resp.ok()) {
                last_diag = "HTTP " + std::to_string(resp.status_code);
                return false;
            }
            if (!Json::parse(resp.body, parsed) || !parsed.is_object()) {
                last_diag = "non-JSON";
                return false;
            }
            int ec = parsed["errCode"].as_int(0);
            if (ec == 0) ec = parsed["errcode"].as_int(0);
            if (ec == -2012) { session_expired = true; last_diag = "-2012"; return false; }
            if (ec != 0) { last_diag = "err " + std::to_string(ec); return false; }
            return true;
        };
        if (ok_parse(r)) return true;
        if (session_expired && try_renew_session()) {
            session_expired = false;
            auto hdrs = extra_hdrs;
            if (hdrs.count("skey")) hdrs["skey"] = http_.get_cookie("wr_skey");
            r = http_.get(url, hdrs);
            return ok_parse(r);
        }
        return false;
    };

    std::string enc_id = weread_percent_encode(book_id);
    std::string mp_referer = "https://weread.qq.com/web/mp/reader/" + weread_hash_id(book_id);
    std::map<std::string, std::string> mp_hdrs = {{"Referer", mp_referer}};

    // 1. Primary: GET https://weread.qq.com/web/mp/articles?bookId=...&offset=... (paginated by push groups)
    int group_offset = 0;
    for (int page = 0; page < 5; ++page) {
        Json j;
        std::string url = "https://weread.qq.com/web/mp/articles?bookId=" + enc_id +
                          "&offset=" + std::to_string(group_offset);
        if (!fetch_json_with_renew(url, j, mp_hdrs)) {
            log_warn("WeReadApi", "MP articles page " + std::to_string(page) + " failed (" + last_diag + ")");
            break;
        }
        int groups = j["reviews"].is_array() ? static_cast<int>(j["reviews"].as_array().size()) : 0;
        if (groups == 0 && j["data"].is_object() && j["data"]["reviews"].is_array()) {
            groups = static_cast<int>(j["data"]["reviews"].as_array().size());
        }
        size_t before = out.size();
        parse_reviews(j, out);
        size_t added = out.size() - before;
        group_offset += groups;
        if (groups == 0 || added == 0) break;
        if (j["length"].is_number() && j["length"].as_int(1) <= 0) break;
    }

    // 2. Fallback: GET https://weread.qq.com/web/mp/cover?bookId=... (latest article)
    if (out.empty()) {
        Json j;
        if (fetch_json_with_renew("https://weread.qq.com/web/mp/cover?bookId=" + enc_id, j, mp_hdrs)) {
            parse_reviews(j, out);
        }
    }

    // Merge with any previously cached articles so historical entries are preserved across updates
    if (!out.empty()) {
        std::ifstream ifs(meta_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            Json cj;
            if (Json::parse(ss.str(), cj) && cj.is_object() && cj["mp_articles"].is_array()) {
                for (const auto& it : cj["mp_articles"].as_array()) {
                    std::string rid = it["reviewId"].as_string();
                    std::string title = it["title"].as_string();
                    if (rid.empty() || title.empty()) continue;
                    bool exists = false;
                    for (const auto& e : out) {
                        if (e.review_id == rid) { exists = true; break; }
                    }
                    if (!exists) {
                        ChapterInfo ci;
                        ci.chapter_uid = static_cast<int>(out.size()) + 1;
                        ci.chapter_idx = ci.chapter_uid;
                        ci.title = std::move(title);
                        ci.level = 1;
                        ci.review_id = std::move(rid);
                        out.push_back(std::move(ci));
                    }
                }
            }
        }
    }

    if (!out.empty()) {
        Json cache = Json::object();
        Json arr = Json::array();
        for (const auto& ci : out) {
            Json item = Json::object();
            item["reviewId"] = ci.review_id;
            item["title"] = ci.title;
            arr.push_back(std::move(item));
        }
        cache["mp_articles"] = std::move(arr);
        std::ofstream ofs(meta_file);
        if (ofs.is_open()) ofs << cache.dump();
        // Keep mp_cover.json in sync with the latest article title for the bookshelf cover
        {
            std::string cover_meta = cfg_.cache_dir() + "/" + book_id + "/mp_cover.json";
            int64_t prev_ver = 0;
            std::ifstream cifs(cover_meta);
            if (cifs.is_open()) {
                std::ostringstream css;
                css << cifs.rdbuf();
                Json cj;
                if (Json::parse(css.str(), cj) && cj.is_object()) prev_ver = cj["version"].as_int64(0);
            }
            Json cj = Json::object();
            cj["version"] = prev_ver;
            cj["title"] = out[0].title;
            std::ofstream cofs(cover_meta);
            if (cofs.is_open()) cofs << cj.dump();
        }
        log_info("WeReadApi", "Fetched " + std::to_string(out.size()) + " MP articles for " + book_id);
        return true;
    }

    // Offline fallback to cached MP article list
    std::ifstream ifs(meta_file);
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        Json j;
        if (Json::parse(ss.str(), j) && j.is_object() && j["mp_articles"].is_array()) {
            for (const auto& it : j["mp_articles"].as_array()) {
                std::string rid = it["reviewId"].as_string();
                std::string title = it["title"].as_string();
                if (rid.empty() || title.empty()) continue;
                ChapterInfo ci;
                ci.chapter_uid = static_cast<int>(out.size()) + 1;
                ci.chapter_idx = ci.chapter_uid;
                ci.title = std::move(title);
                ci.level = 1;
                ci.review_id = std::move(rid);
                out.push_back(std::move(ci));
            }
            if (!out.empty()) {
                log_info("WeReadApi", "Loaded cached MP articles for " + book_id);
                return true;
            }
        }
    }

    if (err) {
        if (session_expired) *err = "登录已过期(-2012)，请返回书架点击刷新或重新登录";
        else *err = "公众号文章列表加载失败(" + (last_diag.empty() ? "empty" : last_diag) + ")";
    }
    return false;
}

std::string WeReadApi::fetch_mp_latest_title(const std::string& book_id, int64_t book_version,
                                             bool allow_network) {
    if (book_id.empty()) return "";
    std::string dir = cfg_.cache_dir() + "/" + book_id;
    std::string cover_meta = dir + "/mp_cover.json";

    // 1. Fast path: local cache hit when version matches (or no version provided)
    std::string cached_title;
    int64_t cached_ver = 0;
    {
        std::ifstream ifs(cover_meta);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            Json cj;
            if (Json::parse(ss.str(), cj) && cj.is_object()) {
                cached_title = cj["title"].as_string();
                cached_ver = cj["version"].as_int64(0);
            }
        }
    }
    if (!cached_title.empty() && (!allow_network || book_version <= 0 || cached_ver == book_version)) {
        return cached_title;
    }
    if (!allow_network) {
        std::ifstream ifs(chapters_meta_path(book_id));
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            Json j;
            if (Json::parse(ss.str(), j) && j.is_object() &&
                j["mp_articles"].is_array() && !j["mp_articles"].as_array().empty()) {
                return j["mp_articles"].as_array()[0]["title"].as_string();
            }
        }
        return "";
    }
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);

    // Helper to extract the first article title from /web/mp/cover or /web/mp/articles JSON
    auto extract_title = [](const Json& j) -> std::string {
        auto from_item = [](const Json& item) -> std::string {
            if (!item.is_object()) return "";
            const Json& rev = item["review"].is_object() ? item["review"] : item;
            const Json& mp = rev["mpInfo"].is_object() ? rev["mpInfo"] : item["mpInfo"];
            std::string t = mp.is_object() ? mp["title"].as_string() : "";
            if (t.empty()) t = rev["title"].as_string();
            if (t.empty()) t = item["title"].as_string();
            return t;
        };
        auto from_entry = [&](const Json& entry) -> std::string {
            if (!entry.is_object()) return "";
            if (entry["subReviews"].is_array()) {
                for (const auto& sub : entry["subReviews"].as_array()) {
                    std::string t = from_item(sub);
                    if (!t.empty()) return t;
                }
            }
            return from_item(entry);
        };
        if (j["reviews"].is_array()) {
            for (const auto& it : j["reviews"].as_array()) {
                std::string t = from_entry(it);
                if (!t.empty()) return t;
            }
        }
        if (j["data"].is_object()) {
            if (j["data"]["reviews"].is_array()) {
                for (const auto& it : j["data"]["reviews"].as_array()) {
                    std::string t = from_entry(it);
                    if (!t.empty()) return t;
                }
            }
            std::string t = from_entry(j["data"]);
            if (!t.empty()) return t;
        }
        if (j["articles"].is_array()) {
            for (const auto& it : j["articles"].as_array()) {
                std::string t = from_entry(it);
                if (!t.empty()) return t;
            }
        }
        return from_entry(j);
    };

    std::string enc_id = weread_percent_encode(book_id);
    std::string mp_referer = "https://weread.qq.com/web/mp/reader/" + weread_hash_id(book_id);
    std::map<std::string, std::string> mp_hdrs = {{"Referer", mp_referer}};

    auto fetch_endpoint = [&](const std::string& url) -> std::string {
        auto r = http_.get(url, mp_hdrs);
        Json j;
        if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
            int ec = j["errCode"].as_int(0);
            if (ec == 0) ec = j["errcode"].as_int(0);
            if (ec == -2012 && try_renew_session()) {
                r = http_.get(url, mp_hdrs);
                if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) return "";
                ec = j["errCode"].as_int(0);
                if (ec == 0) ec = j["errcode"].as_int(0);
            }
            if (ec == 0) return extract_title(j);
        }
        return "";
    };

    // 2. Primary: lightweight /web/mp/cover endpoint; fallback to first page of /web/mp/articles
    std::string title = fetch_endpoint("https://weread.qq.com/web/mp/cover?bookId=" + enc_id);
    if (title.empty()) {
        title = fetch_endpoint("https://weread.qq.com/web/mp/articles?bookId=" + enc_id + "&offset=0");
    }

    if (!title.empty()) {
        Json cj = Json::object();
        cj["version"] = book_version;
        cj["title"] = title;
        std::ofstream ofs(cover_meta);
        if (ofs.is_open()) ofs << cj.dump();
        return title;
    }

    // 3. Offline fallback: stale mp_cover.json or cached chapters.json mp_articles[0]
    if (!cached_title.empty()) return cached_title;
    std::ifstream ifs(chapters_meta_path(book_id));
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        Json j;
        if (Json::parse(ss.str(), j) && j.is_object() &&
            j["mp_articles"].is_array() && !j["mp_articles"].as_array().empty()) {
            return j["mp_articles"].as_array()[0]["title"].as_string();
        }
    }
    return "";
}

namespace {

std::string js_unescape_mp(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char nx = raw[i + 1];
            if (nx == 'n') { out.push_back('\n'); ++i; continue; }
            if (nx == 'r') { ++i; continue; }
            if (nx == 't') { out.push_back(' '); ++i; continue; }
            if (nx == '/' || nx == '"' || nx == '\'' || nx == '\\') {
                out.push_back(nx); ++i; continue;
            }
            if (nx == 'x' && i + 3 < raw.size()) {
                auto hexv = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
                    return -1;
                };
                int hi = hexv(raw[i + 2]), lo = hexv(raw[i + 3]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    i += 3;
                    continue;
                }
            }
            if (nx == 'u' && i + 5 < raw.size()) {
                unsigned int cp = 0;
                bool ok = true;
                for (int k = 0; k < 4; ++k) {
                    char ch = raw[i + 2 + k];
                    int v = -1;
                    if (ch >= '0' && ch <= '9') v = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') v = ch - 'a' + 10;
                    else if (ch >= 'A' && ch <= 'F') v = ch - 'A' + 10;
                    if (v < 0) { ok = false; break; }
                    cp = (cp << 4) | static_cast<unsigned int>(v);
                }
                if (ok) {
                    if (cp < 0x80) out.push_back(static_cast<char>(cp));
                    else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    i += 5;
                    continue;
                }
            }
        }
        out.push_back(raw[i]);
    }
    return out;
}

std::string extract_js_string_after(const std::string& src, size_t pos, size_t* out_end = nullptr) {
    size_t i = pos;
    while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n' ||
                              src[i] == ':' || src[i] == '=')) ++i;
    if (src.compare(i, 8, "JsDecode") == 0) {
        i += 8;
        while (i < src.size() && (src[i] == ' ' || src[i] == '\t' || src[i] == '(')) ++i;
    }
    if (i >= src.size() || (src[i] != '\'' && src[i] != '"')) return "";
    char q = src[i++];
    size_t start = i;
    while (i < src.size()) {
        if (src[i] == '\\' && i + 1 < src.size()) { i += 2; continue; }
        if (src[i] == q) break;
        ++i;
    }
    if (out_end) *out_end = (i < src.size() ? i + 1 : i);
    return js_unescape_mp(src.substr(start, i - start));
}

// Parse WeChat "图文消息 / 小绿书" inline script payload (picture_page_info_list + content_noencode)
std::string extract_mp_picture_post(const std::string& html) {
    std::string out;

    // 1. Extract images from picture_page_info_list
    size_t plist = html.find("picture_page_info_list");
    if (plist != std::string::npos) {
        size_t lb = html.find('[', plist);
        if (lb != std::string::npos) {
            int depth = 0;
            bool in_q = false;
            char qch = 0;
            size_t rb = lb;
            for (; rb < html.size(); ++rb) {
                char c = html[rb];
                if (in_q) {
                    if (c == '\\' && rb + 1 < html.size()) { ++rb; continue; }
                    if (c == qch) in_q = false;
                    continue;
                }
                if (c == '\'' || c == '"') { in_q = true; qch = c; continue; }
                if (c == '[') ++depth;
                else if (c == ']') {
                    --depth;
                    if (depth == 0) break;
                }
            }
            if (rb > lb) {
                std::string arr = html.substr(lb, rb - lb + 1);
                std::vector<std::string> seen_urls;
                size_t cur = 0;
                while (cur < arr.size()) {
                    size_t cp = arr.find("cdn_url", cur);
                    if (cp == std::string::npos) break;
                    size_t after_key = cp + 7;
                    if (after_key < arr.size() && (arr[after_key] == '"' || arr[after_key] == '\'')) ++after_key;
                    size_t endp = after_key;
                    std::string u = extract_js_string_after(arr, after_key, &endp);
                    cur = std::max(cp + 7, endp);
                    // Clean HTML-escaped &amp; inside URL
                    size_t amp = 0;
                    while ((amp = u.find("&amp;", amp)) != std::string::npos) u.replace(amp, 5, "&");
                    if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) continue;
                    bool dup = false;
                    for (const auto& s : seen_urls) if (s == u) { dup = true; break; }
                    if (dup) continue;
                    seen_urls.push_back(u);

                    // Probe optional width/height near this item
                    int iw = 0, ih = 0;
                    size_t obj_end = arr.find('}', cp);
                    size_t win_end = (obj_end != std::string::npos && obj_end - cp < 600) ? obj_end : std::min(arr.size(), cp + 400);
                    std::string seg = arr.substr(cp, win_end - cp);
                    auto find_num = [&](const char* key) -> int {
                        size_t kp = seg.find(key);
                        if (kp == std::string::npos) return 0;
                        kp += std::strlen(key);
                        while (kp < seg.size() && !std::isdigit(static_cast<unsigned char>(seg[kp]))) ++kp;
                        return kp < seg.size() ? std::atoi(seg.c_str() + kp) : 0;
                    };
                    iw = find_num("width");
                    ih = find_num("height");
                    out += "<p><img src=\"" + u + "\"";
                    if (iw > 0 && ih > 0) {
                        out += " orgwidth=\"" + std::to_string(iw) + "\" orgheight=\"" + std::to_string(ih) + "\"";
                    }
                    out += "/></p>\n";
                }
            }
        }
    }

    // 2. Extract text body from content_noencode
    size_t cpos = html.find("content_noencode");
    if (cpos != std::string::npos) {
        size_t after_key = cpos + 16;
        if (after_key < html.size() && (html[after_key] == '"' || html[after_key] == '\'')) ++after_key;
        std::string txt = extract_js_string_after(html, after_key);
        if (!txt.empty()) {
            // Unescape common HTML entities if double-encoded inside JsDecode
            auto rep_all = [&](const char* from, const char* to) {
                size_t p = 0;
                size_t fl = std::strlen(from), tl = std::strlen(to);
                while ((p = txt.find(from, p)) != std::string::npos) {
                    txt.replace(p, fl, to);
                    p += tl;
                }
            };
            rep_all("&amp;", "&");
            rep_all("&nbsp;", " ");
            size_t start = 0;
            while (start < txt.size()) {
                size_t nl = txt.find('\n', start);
                std::string line = (nl == std::string::npos) ? txt.substr(start) : txt.substr(start, nl - start);
                size_t b = 0, e = line.size();
                while (b < e && (line[b] == ' ' || line[b] == '\t' || line[b] == '\r')) ++b;
                while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r')) --e;
                if (e > b) {
                    out += "<p>" + line.substr(b, e - b) + "</p>\n";
                }
                if (nl == std::string::npos) break;
                start = nl + 1;
            }
        }
    }
    return out;
}

bool is_mp_rate_limit_html(const std::string& html) {
    if (html.empty()) return true;
    if (html.find("id=\"js_content\"") != std::string::npos ||
        html.find("id='js_content'") != std::string::npos) {
        return false;
    }
    if (html.size() < 8192) {
        if (html.find("操作频繁") != std::string::npos ||
            html.find("请稍后再试") != std::string::npos ||
            html.find("访问过于频繁") != std::string::npos ||
            html.find("当前环境异常") != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

bool WeReadApi::fetch_mp_article_content(const std::string& book_id, const std::string& review_id,
                                         std::string& out_html, std::string* err, bool force_refresh) {
    static constexpr const char* kMpCacheMarker = "<!--mpClean:3-->\n";
    if (review_id.empty()) {
        if (err) *err = "缺少公众号文章 reviewId";
        return false;
    }
    std::string cache_path = chapter_cache_path(book_id, 0, review_id);
    if (!force_refresh) {
        std::ifstream ifs(cache_path);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string cached = ss.str();
            if (cached.rfind("<!--mpClean:3-->", 0) == 0 && cached.size() > 18) {
                std::string body = cached.substr(cached.find('\n') + 1);
                if (!is_mp_rate_limit_html(body)) {
                    out_html = std::move(body);
                    return true;
                }
                // Auto-heal poisoned cache from previous WeChat rate-limit response
                ifs.close();
                std::remove(cache_path.c_str());
                log_warn("WeReadApi", "Purged poisoned rate-limit MP cache for " + review_id);
            }
        }
    }

    std::string url = "https://weread.qq.com/web/mp/content?reviewId=" + weread_percent_encode(review_id);
    std::string mp_referer = "https://weread.qq.com/web/mp/reader/" + weread_hash_id(book_id);
    std::map<std::string, std::string> mp_hdrs = {{"Referer", mp_referer}};

    auto r = http_.get(url, mp_hdrs);
    if (!r.ok()) r = http_.get(url, mp_hdrs);
    if (r.ok() && r.body.find("-2012") != std::string::npos && try_renew_session()) {
        r = http_.get(url, mp_hdrs);
    }
    if (r.ok() && is_mp_rate_limit_html(r.body)) {
        // Brief backoff & single retry with Referer header if WeChat rate-limited the burst
        ::usleep(1500000);
        r = http_.get(url, mp_hdrs);
    }
    if (!r.ok() || r.body.empty()) {
        if (err) *err = "公众号文章内容获取失败，请检查网络后重试";
        return false;
    }

    std::string html = r.body;
    // Unwrap if WeRead returned JSON instead of raw HTML
    size_t first_nb = html.find_first_not_of(" \t\r\n");
    if (first_nb != std::string::npos && html[first_nb] == '{') {
        Json j;
        if (Json::parse(html, j) && j.is_object()) {
            int ec = j["errCode"].as_int(0);
            if (ec == 0) ec = j["errcode"].as_int(0);
            if (ec != 0) {
                if (err) *err = "公众号文章加载失败(" + std::to_string(ec) + ")";
                return false;
            }
            std::string d = j["data"].as_string();
            if (d.empty()) d = j["content"].as_string();
            if (!d.empty()) html = std::move(d);
        }
    }

    if (is_mp_rate_limit_html(html)) {
        if (err) *err = "微信接口限流（操作频繁），请稍等几秒后重试";
        return false;
    }

    // Slice clean article body (#js_content); if absent (WeChat 图文消息/小绿书), extract from inline script!
    size_t jc = html.find("id=\"js_content\"");
    if (jc == std::string::npos) jc = html.find("id='js_content'");
    if (jc != std::string::npos) {
        size_t gt = html.find('>', jc);
        if (gt != std::string::npos) {
            html = html.substr(gt + 1);
        }
        for (const char* stop_marker : {
                 "id=\"js_tags\"", "id=\"js_pc_qr_code\"", "id=\"js_view_source\"",
                 "id=\"content_bottom_area\"", "class=\"rich_media_tool\""
             }) {
            size_t sp = html.find(stop_marker);
            if (sp != std::string::npos) {
                size_t lt = html.rfind('<', sp);
                html.resize(lt != std::string::npos ? lt : sp);
            }
        }
    } else {
        std::string pic_post = extract_mp_picture_post(html);
        if (!pic_post.empty()) {
            log_info("WeReadApi", "Extracted WeChat picture-post (小绿书) HTML for " + review_id +
                     " len=" + std::to_string(pic_post.size()));
            html = std::move(pic_post);
        }
    }

    if (html.empty()) {
        if (err) *err = "公众号文章正文为空";
        return false;
    }

    out_html = std::move(html);
    std::ofstream ofs(cache_path);
    if (ofs.is_open()) ofs << kMpCacheMarker << out_html;
    return true;
}

bool WeReadApi::fetch_chapters(const std::string& book_id, std::vector<ChapterInfo>& out, std::string* err) {
    if (book_id.rfind("MP_", 0) == 0) {
        return fetch_mp_articles(book_id, out, err);
    }

    Json req = Json::object();
    Json ids = Json::array();
    ids.push_back(book_id);
    req["bookIds"] = std::move(ids);

    std::string meta_file = chapters_meta_path(book_id);
    std::string raw_json;
    bool from_cache = false;
    bool session_expired = false;

    auto is_valid_chapters_json = [&](const std::string& body, Json& parsed) -> bool {
        if (!Json::parse(body, parsed) || !parsed.is_object()) return false;
        if (parsed["errCode"].as_int(0) == -2012 || parsed["errcode"].as_int(0) == -2012) {
            session_expired = true;
            return false;
        }
        const auto& d = parsed["data"].as_array();
        return !d.empty() && !d[0]["updated"].as_array().empty();
    };

    Json j;
    // Cache-first for regular published books: chapter list is immutable once downloaded,
    // so opening an offline/cached book skips the chapterInfos network round-trip completely!
    {
        std::ifstream ifs(meta_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string cached = ss.str();
            if (is_valid_chapters_json(cached, j)) {
                raw_json = std::move(cached);
                from_cache = true;
                log_info("WeReadApi", "Fast-loaded chapters.json from local cache for " + book_id);
            }
        }
    }

    if (!from_cache) {
        std::string payload = req.dump();
        auto r = http_.post_json("https://weread.qq.com/web/book/chapterInfos", payload);
        bool ok_net = (r.ok() && is_valid_chapters_json(r.body, j));
        if (!ok_net && session_expired && try_renew_session()) {
            session_expired = false;
            r = http_.post_json("https://weread.qq.com/web/book/chapterInfos", payload);
            ok_net = (r.ok() && is_valid_chapters_json(r.body, j));
        }
        if (ok_net) {
            raw_json = r.body;
        } else {
            if (err) {
                if (session_expired) *err = "登录已过期(-2012)，请返回书架点击刷新或重新登录";
                else *err = "chapterInfos failed: " + (r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
            }
            return false;
        }
    }

    out.clear();
    const auto& data = j["data"].as_array();
    if (!data.empty()) {
        for (const auto& ch : data[0]["updated"].as_array()) {
            ChapterInfo ci;
            ci.chapter_uid = ch["chapterUid"].as_int(0);
            ci.chapter_idx = ch["chapterIdx"].as_int(0);
            ci.title = ch["title"].as_string();
            ci.level = ch["level"].as_int(1);
            ci.word_count = ch["wordCount"].as_int(0);
            out.push_back(std::move(ci));
        }
    }
    std::sort(out.begin(), out.end(), [](const ChapterInfo& a, const ChapterInfo& b) {
        return a.chapter_idx < b.chapter_idx;
    });

    if (!out.empty() && !from_cache) {
        std::ofstream ofs(meta_file);
        if (ofs.is_open()) ofs << raw_json;
    }
    log_info("WeReadApi", "Fetched " + std::to_string(out.size()) + " chapters for book " + book_id);
    return !out.empty();
}

std::string WeReadApi::ensure_psvts(const std::string& book_id) {
    {
        std::lock_guard<std::mutex> lk(psvts_mu_);
        auto it = psvts_cache_.find(book_id);
        if (it != psvts_cache_.end() && !it->second.empty()) return it->second;
    }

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
                {
                    std::lock_guard<std::mutex> lk(psvts_mu_);
                    psvts_cache_[book_id] = psvts;
                }
                log_info("WeReadApi", "Acquired reader psvts for book " + book_id);
                return psvts;
            }
        }
    }
    return weread_hash_id(std::to_string(static_cast<int64_t>(std::time(nullptr))));
}

bool WeReadApi::fetch_chapter_content(const std::string& book_id, int chapter_uid, const std::string& format,
                                      std::string& out_html, std::string* err, bool force_refresh,
                                      const std::string& review_id) {
    if (!review_id.empty() || book_id.rfind("MP_", 0) == 0) {
        return fetch_mp_article_content(book_id, review_id, out_html, err, force_refresh);
    }

    std::string cache_path = chapter_cache_path(book_id, chapter_uid);
    if (!force_refresh) {
        std::ifstream ifs(cache_path);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string cached = ss.str();
            // Auto-ignore previously cached short trial/paywall previews so VIP/purchased
            // accounts always re-fetch the full chapter (strict check so short chapters with "..." still cache!)
            bool stale_preview = (cached.size() < 600 &&
                                  (cached.find("试读") != std::string::npos ||
                                   cached.find("购买后") != std::string::npos ||
                                   cached.find("开通会员") != std::string::npos));
            if (!cached.empty() && !stale_preview) {
                out_html = std::move(cached);
                return true;
            }
        }
    }

    std::string hashed_b = weread_hash_id(book_id);
    std::string hashed_c = weread_hash_id(std::to_string(chapter_uid));
    int64_t ct = static_cast<int64_t>(std::time(nullptr));
    std::string ps = ensure_psvts(book_id);
    std::string pc = weread_hash_id(std::to_string(ct));

    std::map<std::string, std::string> sign_params = {
        {"b", hashed_b},
        {"c", hashed_c},
        {"ct", std::to_string(ct)},
        {"pc", pc},
        {"prevChapter", "false"},
        {"ps", ps},
        {"r", "0"},
        {"sc", "1"},
        {"st", "0"}
    };
    std::string sig = weread_cal_hash(weread_sorted_query(sign_params));

    Json req = Json::object();
    req["b"] = hashed_b;
    req["c"] = hashed_c;
    req["ct"] = ct;
    req["pc"] = pc;
    req["prevChapter"] = false;
    req["ps"] = ps;
    req["r"] = "0";
    req["sc"] = 1;
    req["st"] = 0;
    req["s"] = sig;

    std::vector<std::string> endpoints;
    if (format == "txt") {
        endpoints = {
            "https://weread.qq.com/web/book/chapter/t_0",
            "https://weread.qq.com/web/book/chapter/t_1"
        };
    } else {
        endpoints = {
            "https://weread.qq.com/web/book/chapter/e_0",
            "https://weread.qq.com/web/book/chapter/e_1",
            "https://weread.qq.com/web/book/chapter/e_3"
        };
    }

    auto fetch_slices = [&](std::vector<std::string>& out_parts, bool& hit_expired) -> bool {
        out_parts.clear();
        hit_expired = false;
        std::string payload = req.dump();
        for (const auto& ep : endpoints) {
            auto r = http_.post_json(ep, payload);
            if (!r.ok()) {
                // One automatic retry for transient Wi-Fi / TLS hiccups
                r = http_.post_json(ep, payload);
            }
            if (!r.ok()) {
                if (err) *err = "网络请求失败，请检查 Wi-Fi 后重试";
                return false;
            }
            if (r.body.find("-2012") != std::string::npos) {
                hit_expired = true;
                return false;
            }
            out_parts.push_back(std::move(r.body));
        }
        return true;
    };

    std::vector<std::string> parts;
    bool hit_expired = false;
    if (!fetch_slices(parts, hit_expired)) {
        if (hit_expired && try_renew_session()) {
            if (!fetch_slices(parts, hit_expired)) return false;
        } else {
            return false;
        }
    }

    out_html = decode_weread_chapter(parts);
    if (out_html.empty()) {
        if (err) *err = "Failed to decode chapter content";
        return false;
    }

    // Do not permanently cache short trial/paywall preview notices
    bool looks_like_preview = (out_html.size() < 600 &&
                               (out_html.find("试读") != std::string::npos ||
                                out_html.find("购买后") != std::string::npos ||
                                out_html.find("开通会员") != std::string::npos));
    if (!looks_like_preview) {
        std::ofstream ofs(cache_path);
        if (ofs.is_open()) ofs << out_html;
    }
    return true;
}

bool WeReadApi::fetch_image(const std::string& book_id, const std::string& image_url, std::string& out_local_path) {
    if (image_url.empty()) return false;
    std::string path = image_cache_path(book_id, image_url);
    if (file_nonempty(path)) {
        out_local_path = path;
        return true;
    }
    auto r = http_.get(image_url);
    if (!r.ok() || r.body.empty()) return false;
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs.is_open()) return false;
    ofs.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
    if (!ofs.good()) return false;
    out_local_path = path;
    return true;
}

std::string WeReadApi::cached_image_path(const std::string& book_id, const std::string& image_url) const {
    if (book_id.empty() || image_url.empty()) return "";
    std::string path = cfg_.cache_dir() + "/" + book_id + "/img_" + md5_hex(image_url) + ".bin";
    return file_nonempty(path) ? path : "";
}

bool WeReadApi::fetch_cover(const std::string& book_id, const std::string& cover_url,
                            std::string& out_local_path, bool hd) {
    if (book_id.empty() || cover_url.empty()) return false;
    std::string dir = cfg_.cache_dir() + "/covers";
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    std::string path = dir + "/" + book_id + (hd ? "_hd.img" : ".img");
    if (file_nonempty(path)) {
        out_local_path = path;
        return true;
    }

    auto try_download = [&](const std::string& url) -> bool {
        auto r = http_.get(url);
        if (!r.ok() || r.body.size() < 512) return false;
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs.is_open()) return false;
        ofs.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
        if (!ofs.good()) return false;
        out_local_path = path;
        return true;
    };

    // Detect prefix after last '/' (e.g. /s_, /t5_, /t6_, /t7_, /t8_) and upgrade resolution
    size_t slash = cover_url.rfind('/');
    size_t us = (slash != std::string::npos) ? cover_url.find('_', slash + 1) : std::string::npos;
    if (slash != std::string::npos && us != std::string::npos && us - slash <= 4) {
        std::string head = cover_url.substr(0, slash + 1);
        std::string tail = cover_url.substr(us + 1);
        if (hd) {
            for (const char* pfx : {"t9_", "t8_", "t7_", "t6_"}) {
                if (try_download(head + pfx + tail)) return true;
            }
        } else {
            if (try_download(head + "t6_" + tail)) return true;
        }
    }

    return try_download(cover_url);
}

std::string WeReadApi::cached_cover_path(const std::string& book_id, bool hd) const {
    if (book_id.empty()) return "";
    std::string dir = cfg_.cache_dir() + "/covers";
    if (hd) {
        std::string hd_path = dir + "/" + book_id + "_hd.img";
        if (file_nonempty(hd_path)) return hd_path;
    }
    std::string std_path = dir + "/" + book_id + ".img";
    if (file_nonempty(std_path)) return std_path;
    return "";
}

bool WeReadApi::is_book_offline(const std::string& book_id) const {
    if (book_id.empty()) return false;
    std::string marker = cfg_.cache_dir() + "/" + book_id + "/.offline";
    struct stat st{};
    if (::stat(marker.c_str(), &st) == 0) return true;

    // Fallback for books downloaded before .offline marker existed
    std::ifstream ifs(chapters_meta_path(book_id));
    if (!ifs.is_open()) return false;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_object()) return false;
    const auto& data = j["data"].as_array();
    if (data.empty()) return false;
    const auto& updated = data[0]["updated"].as_array();
    if (updated.empty()) return false;
    int total = 0;
    for (const auto& item : updated) {
        int uid = item["chapterUid"].as_int(0);
        if (uid <= 0) continue;
        ++total;
        if (!is_chapter_cached(book_id, uid)) return false; // Short-circuit on first missing chapter!
    }
    if (total > 0) {
        // Persist .offline marker so future checks take a single stat() (< 0.05ms)
        std::ofstream mf(marker);
        if (mf.is_open()) mf << "1";
        return true;
    }
    return false;
}

int WeReadApi::download_full_book(const BookItem& book, const std::vector<ChapterInfo>& chapters,
                                  const DownloadProgressCb& cb, bool force_refresh) {
    int total = static_cast<int>(chapters.size());
    int done = 0;
    if (force_refresh) {
        std::string marker = cfg_.cache_dir() + "/" + book.book_id + "/.offline";
        std::remove(marker.c_str());
    }

    auto download_one = [&](const ChapterInfo& ch, bool force) -> bool {
        std::string html;
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (fetch_chapter_content(book.book_id, ch.chapter_uid, book.format, html, nullptr, force, ch.review_id)) {
                // Verify file actually landed on disk (e.g. skip trial-only notice that wasn't cached)
                if (is_chapter_cached(book.book_id, ch.chapter_uid, ch.review_id)) {
                    auto blocks = Paginator::html_to_blocks(html, book.book_id);
                    for (const auto& blk : blocks) {
                        if (blk.kind == ContentBlock::Kind::Image && !blk.image_url.empty()) {
                            std::string img_path;
                            fetch_image(book.book_id, blk.image_url, img_path);
                        }
                        for (const auto& ref : blk.inline_images) {
                            if (!ref.url.empty()) {
                                std::string img_path;
                                fetch_image(book.book_id, ref.url, img_path);
                            }
                        }
                    }
                    return true;
                }
            }
            if (attempt == 0) {
                ::usleep(350000);
            }
        }
        // Empty 0-word publisher divider/placeholder chapters should not block full-book offline status
        if (ch.word_count == 0 && ch.review_id.empty() && book.book_id.rfind("MP_", 0) != 0) {
            std::string cp = chapter_cache_path(book.book_id, ch.chapter_uid);
            std::ofstream ofs(cp);
            if (ofs.is_open()) {
                ofs << "<p></p>";
                return true;
            }
        }
        return false;
    };

    const useconds_t pacing_us = (total > 200) ? 350000 : 250000;
    std::vector<int> failed_indices;
    bool cancelled = false;
    bool rate_limited = false;
    int consecutive_fails = 0;

    for (int i = 0; i < total; ++i) {
        const auto& ch = chapters[static_cast<size_t>(i)];
        bool was_cached = !force_refresh && is_chapter_cached(book.book_id, ch.chapter_uid, ch.review_id);
        if (download_one(ch, force_refresh)) {
            ++done;
            consecutive_fails = 0;
        } else {
            ++consecutive_fails;
            failed_indices.push_back(i);
            log_warn("WeReadApi", "Chapter download failed (" + std::to_string(consecutive_fails) +
                                  " in a row): " + book.book_id + " #" + std::to_string(ch.chapter_uid));

            // Circuit breaker: after 5 consecutive failures, renew session + cool down 3s and test once;
            // if still failing, abort immediately instead of spinning through hundreds of chapters!
            if (consecutive_fails >= 5) {
                log_warn("WeReadApi", "5 consecutive failures — cooling down 3s and retrying session for " + book.book_id);
                try_renew_session();
                ::usleep(3000000);
                if (download_one(ch, false)) {
                    ++done;
                    failed_indices.pop_back();
                    consecutive_fails = 0;
                } else {
                    log_warn("WeReadApi", "Rate limit / network block confirmed; stopping download early for " +
                                          book.book_id + " at " + std::to_string(done) + "/" + std::to_string(total));
                    rate_limited = true;
                    break;
                }
            }
        }
        if (cb && !cb(done, total, ch.title)) {
            log_info("WeReadApi", "Full-book download cancelled at chapter " + std::to_string(i + 1));
            cancelled = true;
            break;
        }
        if (!was_cached) {
            ::usleep(pacing_us); // Gentle pacing to avoid WeRead web API rate limiting
        }
    }

    // Final retry pass ONLY for isolated transient failures (never after rate-limit circuit break!)
    if (!cancelled && !rate_limited && !failed_indices.empty() && failed_indices.size() <= 15) {
        ::usleep(1000000);
        int retry_consec_fail = 0;
        for (int idx : failed_indices) {
            const auto& ch = chapters[static_cast<size_t>(idx)];
            if (download_one(ch, false)) {
                ++done;
                retry_consec_fail = 0;
            } else if (++retry_consec_fail >= 3) {
                break;
            }
            if (cb && !cb(done, total, ch.title)) {
                cancelled = true;
                break;
            }
            ::usleep(pacing_us);
        }
    }

    if (!cancelled && total > 0 && done >= total) {
        std::string marker = cfg_.cache_dir() + "/" + book.book_id + "/.offline";
        std::ofstream ofs(marker);
        if (ofs.is_open()) ofs << done << "\n";
        log_info("WeReadApi", "Marked book offline complete: " + book.book_id + " (" + std::to_string(done) + "/" + std::to_string(total) + ")");
    } else if (!cancelled) {
        log_warn("WeReadApi", "Book offline incomplete: " + book.book_id + " (" + std::to_string(done) + "/" + std::to_string(total) + ")");
    }
    return done;
}

bool WeReadApi::fetch_book_progress(const std::string& book_id, BookProgress& out, std::string* err) {
    auto r = http_.get("https://weread.qq.com/web/book/getProgress?bookId=" + book_id);
    if (!r.ok()) {
        if (err) *err = "getProgress failed: " + r.error;
        return false;
    }
    Json j;
    if (!Json::parse(r.body, j) || !j.is_object()) {
        if (err) *err = "Invalid getProgress JSON";
        return false;
    }
    const Json& b = j["book"];
    if (!b.is_object()) return false;
    out.book_id = book_id;
    out.chapter_uid = b["chapterUid"].as_int(0);
    out.chapter_idx = b["chapterIdx"].as_int(0);
    out.chapter_offset = b["chapterOffset"].as_int(0);
    out.progress_pct = b["progress"].as_int(0);
    out.reading_time_sec = b["readingTime"].as_int64(0);
    out.update_time = b["updateTime"].as_int64(0);
    out.summary = b["summary"].as_string();
    return true;
}

bool WeReadApi::fetch_book_info(const std::string& book_id, BookDetailInfo& out, std::string* err) {
    out = BookDetailInfo{};
    out.book.book_id = book_id;
    if (book_id.empty()) return false;

    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(dir.c_str(), 0755);
    std::string cache_file = dir + "/info.json";

    auto parse_info = [&](const std::string& raw) -> bool {
        Json j;
        if (!Json::parse(raw, j) || !j.is_object()) return false;
        if (j["errCode"].as_int(0) == -2012 || j["errcode"].as_int(0) == -2012) return false;
        if (j["bookId"].as_string().empty() && j["title"].as_string().empty()) return false;

        out.book.book_id = j["bookId"].as_string(book_id);
        out.book.title = j["title"].as_string();
        out.book.author = j["author"].as_string();
        out.book.cover_url = j["cover"].as_string();
        out.book.format = j["format"].as_string("epub");
        out.intro = j["intro"].as_string();
        out.category = j["category"].as_string();
        if (out.category.empty() && j["categories"].is_array() && !j["categories"].as_array().empty()) {
            out.category = j["categories"].as_array()[0]["title"].as_string();
        }
        out.publisher = j["publisher"].as_string();
        out.publish_time = j["publishTime"].as_string();
        if (out.publish_time.size() >= 7) out.publish_time = out.publish_time.substr(0, 7);
        out.word_count = j["totalWords"].as_int(0);
        int nr = j["newRating"].as_int(0);
        if (nr > 100) out.rating_pct = nr / 10;
        else if (nr > 0) out.rating_pct = nr;
        out.rating_count = j["newRatingCount"].as_int(0);
        return true;
    };

    // Cache-first: instant offline synopsis once fetched!
    {
        std::ifstream ifs(cache_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            if (parse_info(ss.str())) {
                return true;
            }
        }
    }

    std::string url = "https://weread.qq.com/web/book/info?bookId=" + book_id;
    auto r = http_.get(url);
    if (r.ok() && (r.body.find("-2012") != std::string::npos)) {
        if (try_renew_session()) {
            r = http_.get(url);
        }
    }
    if (!r.ok()) {
        if (err) *err = r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error;
        return false;
    }
    if (!parse_info(r.body)) {
        if (err) *err = "书籍详情解析失败";
        return false;
    }
    std::ofstream ofs(cache_file);
    if (ofs.is_open()) ofs << r.body;
    return true;
}

namespace {

uint16_t rd_le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t rd_le32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool has_font_ext(const std::string& name) {
    size_t dot = name.rfind('.');
    if (dot == std::string::npos) return false;
    std::string ext = name.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext == "ttf" || ext == "otf" || ext == "ttc";
}

// Stream-extract the first .ttf/.otf/.ttc file from a standard ZIP archive using zlib (low RAM).
bool extract_zip_entry(const std::string& zip_path,
                       const std::function<bool(const std::string&)>& matcher,
                       const std::string& out_path, std::string* err) {
    FILE* fp = std::fopen(zip_path.c_str(), "rb");
    if (!fp) { if (err) *err = "Cannot open zip"; return false; }

    std::fseek(fp, 0, SEEK_END);
    long file_size = std::ftell(fp);
    if (file_size < 22) { std::fclose(fp); if (err) *err = "Invalid zip"; return false; }

    long search_len = std::min<long>(file_size, 65557);
    std::vector<uint8_t> tail(static_cast<size_t>(search_len));
    std::fseek(fp, file_size - search_len, SEEK_SET);
    std::fread(tail.data(), 1, tail.size(), fp);

    long eocd_pos = -1;
    for (long i = search_len - 22; i >= 0; --i) {
        if (rd_le32(tail.data() + i) == 0x06054b50u) {
            eocd_pos = i;
            break;
        }
    }
    if (eocd_pos < 0) { std::fclose(fp); if (err) *err = "EOCD not found"; return false; }

    uint16_t num_entries = rd_le16(tail.data() + eocd_pos + 10);
    uint32_t cd_size = rd_le32(tail.data() + eocd_pos + 12);
    uint32_t cd_offset = rd_le32(tail.data() + eocd_pos + 16);

    std::vector<uint8_t> cd(cd_size);
    std::fseek(fp, static_cast<long>(cd_offset), SEEK_SET);
    if (std::fread(cd.data(), 1, cd.size(), fp) != cd.size()) {
        std::fclose(fp);
        if (err) *err = "Read central dir failed";
        return false;
    }

    uint16_t method = 0;
    uint32_t comp_size = 0;
    uint32_t local_off = 0;
    bool found = false;

    size_t pos = 0;
    for (uint16_t i = 0; i < num_entries && pos + 46 <= cd.size(); ++i) {
        if (rd_le32(cd.data() + pos) != 0x02014b50u) break;
        uint16_t m = rd_le16(cd.data() + pos + 10);
        uint32_t cs = rd_le32(cd.data() + pos + 20);
        uint16_t name_len = rd_le16(cd.data() + pos + 28);
        uint16_t extra_len = rd_le16(cd.data() + pos + 30);
        uint16_t comment_len = rd_le16(cd.data() + pos + 32);
        uint32_t loff = rd_le32(cd.data() + pos + 42);
        if (pos + 46 + name_len <= cd.size()) {
            std::string fname(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
            if (fname.find("__MACOSX") == std::string::npos && matcher(fname)) {
                method = m;
                comp_size = cs;
                local_off = loff;
                found = true;
                break;
            }
        }
        pos += 46 + name_len + extra_len + comment_len;
    }

    if (!found) {
        std::fclose(fp);
        if (err) *err = "Target entry not found inside zip";
        return false;
    }

    uint8_t lhdr[30];
    std::fseek(fp, static_cast<long>(local_off), SEEK_SET);
    if (std::fread(lhdr, 1, 30, fp) != 30 || rd_le32(lhdr) != 0x04034b50u) {
        std::fclose(fp);
        if (err) *err = "Invalid local header";
        return false;
    }
    uint16_t lname_len = rd_le16(lhdr + 26);
    uint16_t lextra_len = rd_le16(lhdr + 28);
    std::fseek(fp, static_cast<long>(local_off + 30 + lname_len + lextra_len), SEEK_SET);

    FILE* out = std::fopen(out_path.c_str(), "wb");
    if (!out) { std::fclose(fp); if (err) *err = "Cannot create output file"; return false; }

    bool ok = false;
    uint8_t in_buf[32768];
    uint8_t out_buf[32768];

    if (method == 0) {
        uint32_t rem = comp_size;
        ok = true;
        while (rem > 0) {
            size_t chunk = std::min<size_t>(rem, sizeof(in_buf));
            if (std::fread(in_buf, 1, chunk, fp) != chunk || std::fwrite(in_buf, 1, chunk, out) != chunk) {
                ok = false;
                break;
            }
            rem -= static_cast<uint32_t>(chunk);
        }
    } else if (method == 8) {
        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
            uint32_t rem = comp_size;
            int ret = Z_OK;
            while (rem > 0 && ret != Z_STREAM_END) {
                size_t chunk = std::min<size_t>(rem, sizeof(in_buf));
                size_t got = std::fread(in_buf, 1, chunk, fp);
                if (got == 0) break;
                rem -= static_cast<uint32_t>(got);
                zs.next_in = in_buf;
                zs.avail_in = static_cast<uInt>(got);
                do {
                    zs.next_out = out_buf;
                    zs.avail_out = sizeof(out_buf);
                    ret = inflate(&zs, Z_NO_FLUSH);
                    if (ret != Z_OK && ret != Z_STREAM_END) break;
                    size_t have = sizeof(out_buf) - zs.avail_out;
                    if (have > 0 && std::fwrite(out_buf, 1, have, out) != have) {
                        ret = Z_ERRNO;
                        break;
                    }
                } while (zs.avail_out == 0);
            }
            ok = (ret == Z_STREAM_END);
            inflateEnd(&zs);
        }
    }

    std::fclose(out);
    std::fclose(fp);
    if (!ok) {
        std::remove(out_path.c_str());
        if (err) *err = "Zip decompress failed";
    }
    return ok;
}

bool extract_font_from_zip(const std::string& zip_path, const std::string& out_path, std::string* err) {
    return extract_zip_entry(zip_path, [](const std::string& fn) { return has_font_ext(fn); }, out_path, err);
}

} // namespace

std::vector<FontItem> WeReadApi::list_fonts() {
    std::vector<FontItem> result;
    std::string font_dir = cfg_.data_dir + "/fonts";
    mkdir(font_dir.c_str(), 0755);

    // 1. WeRead official fonts FIRST (28 TTF/OTF fonts)
    std::string catalog_file = cfg_.data_dir + "/official_fonts.json";
    std::string raw_json;
    auto r = http_.get("https://weread.qq.com/feconfig/font/list?type=android");
    if (r.ok() && r.body.find("\"items\"") != std::string::npos) {
        raw_json = r.body;
        std::ofstream ofs(catalog_file);
        if (ofs.is_open()) ofs << raw_json;
    } else {
        std::ifstream ifs(catalog_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            raw_json = ss.str();
        }
    }

    Json j;
    if (!raw_json.empty() && Json::parse(raw_json, j) && j["items"].is_array()) {
        for (const auto& item : j["items"].as_array()) {
            FontItem fi;
            fi.id = item["font"].as_string();
            fi.name = item["fontName"].as_string();
            fi.suffix = item["suffix"].as_string("ttf");
            fi.url = item["url"].as_string();
            fi.zip_size = item["zipSize"].as_int64(0);
            fi.is_official = true;
            if (fi.id.empty() || fi.url.empty()) continue;

            std::string expected_path = font_dir + "/" + fi.id + "." + fi.suffix;
            if (file_nonempty(expected_path)) {
                fi.local_path = expected_path;
            }
            result.push_back(std::move(fi));
        }
    }

    // 2. Local Kindle /mnt/us/fonts/ fonts AFTER official WeRead fonts
    auto scan_dir = [&](const std::string& dir_path) {
        DIR* dir = ::opendir(dir_path.c_str());
        if (!dir) return;
        while (struct dirent* ent = ::readdir(dir)) {
            std::string name(ent->d_name);
            if (name.empty() || name[0] == '.') continue;
            if (!has_font_ext(name)) continue;
            FontItem fi;
            fi.id = "local_" + name;
            fi.name = name.substr(0, name.rfind('.'));
            fi.suffix = name.substr(name.rfind('.') + 1);
            fi.local_path = dir_path + "/" + name;
            fi.is_official = false;
            result.push_back(std::move(fi));
        }
        ::closedir(dir);
    };
    scan_dir("/mnt/us/fonts");
    return result;
}

bool WeReadApi::download_official_font(FontItem& font,
                                       const HttpClient::ProgressCb& progress_cb,
                                       std::string* err) {
    if (font.url.empty()) return false;
    std::string font_dir = cfg_.data_dir + "/fonts";
    mkdir(font_dir.c_str(), 0755);

    std::string zip_path = font_dir + "/" + font.id + ".zip.tmp";
    std::string out_path = font_dir + "/" + font.id + "." + (font.suffix.empty() ? "ttf" : font.suffix);

    if (!http_.download_file(font.url, zip_path, progress_cb, err)) {
        return false;
    }

    bool ok = extract_font_from_zip(zip_path, out_path, err);
    std::remove(zip_path.c_str());
    if (ok) {
        font.local_path = out_path;
        log_info("WeReadApi", "Downloaded and extracted official font: " + font.name + " -> " + out_path);
    }
    return ok;
}

bool WeReadApi::fetch_hot_search(std::vector<std::string>& out, std::string* err) {
    out.clear();
    auto r = http_.get("https://weread.qq.com/web/search/hot");
    Json j;
    auto parse_ok = [&](const HttpResponse& resp) -> bool {
        if (!resp.ok() || !Json::parse(resp.body, j) || !j.is_object()) return false;
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        return ec == 0;
    };
    if (!parse_ok(r)) {
        int ec = j.is_object() ? (j["errCode"].as_int(0) ? j["errCode"].as_int(0) : j["errcode"].as_int(0)) : 0;
        if (ec == -2012 && try_renew_session()) {
            r = http_.get("https://weread.qq.com/web/search/hot");
            if (!parse_ok(r)) {
                if (err) *err = "热搜加载失败";
                return false;
            }
        } else {
            if (err) *err = "热搜加载失败";
            return false;
        }
    }

    auto add_title = [&](const std::string& t) {
        if (t.empty() || out.size() >= 6) return;
        for (const auto& existing : out) {
            if (existing == t) return;
        }
        out.push_back(t);
    };

    if (j["items"].is_array()) {
        for (const auto& it : j["items"].as_array()) {
            if (!it.is_object()) continue;
            std::string t = it["book"].is_object() ? it["book"]["title"].as_string() : "";
            if (t.empty()) t = it["title"].as_string();
            if (t.empty()) t = it["word"].as_string();
            add_title(t);
        }
    }
    if (out.empty() && j["books"].is_array()) {
        for (const auto& b : j["books"].as_array()) {
            if (!b.is_object()) continue;
            std::string t = b["bookInfo"].is_object() ? b["bookInfo"]["title"].as_string() : b["title"].as_string();
            add_title(t);
        }
    }
    return !out.empty();
}

bool WeReadApi::search_books(const std::string& keyword, std::vector<SearchBookResult>& out, std::string* err) {
    out.clear();
    if (keyword.empty()) return true;

    std::string url = "https://weread.qq.com/web/search/global?keyword=" +
                      weread_percent_encode(keyword) + "&maxIdx=0&fragmentSize=120&count=18";
    auto r = http_.get(url);
    if (!r.ok()) {
        if (err) *err = "搜索请求失败: " + (r.error.empty() ? std::to_string(r.status_code) : r.error);
        return false;
    }

    Json j;
    if (!Json::parse(r.body, j) || !j.is_object()) {
        if (err) *err = "搜索响应解析失败";
        return false;
    }
    // If session expired (-2012), retry via a fresh unauthenticated client since global search is public
    if (j["errCode"].as_int(0) == -2012 || j["errcode"].as_int(0) == -2012) {
        HttpClient anon;
        r = anon.get(url);
        if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
            if (err) *err = "搜索失败 (-2012)";
            return false;
        }
    }

    for (const auto& entry : j["books"].as_array()) {
        const Json& bi = entry["bookInfo"];
        if (!bi.is_object()) continue;
        SearchBookResult sr;
        sr.book.book_id = bi["bookId"].as_string();
        sr.book.title = bi["title"].as_string();
        sr.book.author = bi["author"].as_string();
        sr.book.cover_url = bi["cover"].as_string();
        sr.book.format = bi["format"].as_string("epub");
        sr.intro = bi["intro"].as_string();
        sr.category = bi["category"].as_string();
        sr.publisher = bi["publisher"].as_string();
        int nr = bi["newRating"].as_int(0);
        if (nr > 0) sr.rating_pct = (nr > 100) ? (nr / 10) : nr;
        sr.on_shelf = (entry["readingStatus"].as_int(0) > 0);
        if (!sr.book.book_id.empty()) out.push_back(std::move(sr));
    }
    log_info("WeReadApi", "Search '" + keyword + "' returned " + std::to_string(out.size()) + " books");
    return true;
}

bool WeReadApi::search_in_book(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                               const std::string& keyword, std::vector<BookSearchHit>& out,
                               std::string* err) {
    out.clear();
    if (book_id.empty() || keyword.empty()) return true;

    std::map<int, std::string> ch_titles;
    for (const auto& ch : chapters) ch_titles[ch.chapter_uid] = ch.title;

    auto clean_snippet = [](const std::string& s) -> std::string {
        std::string r;
        r.reserve(s.size());
        bool prev_sp = true;
        for (unsigned char c : s) {
            if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
                if (!prev_sp) { r.push_back(' '); prev_sp = true; }
            } else {
                r.push_back(static_cast<char>(c));
                prev_sp = false;
            }
        }
        while (!r.empty() && r.back() == ' ') r.pop_back();
        return r;
    };

    // 1. Online WeRead full-book search (for standard books; searches entire book even if uncached!)
    bool online_ok = false;
    if (book_id.rfind("MP_", 0) != 0) {
        std::string url = "https://weread.qq.com/web/book/search?bookId=" +
                          weread_percent_encode(book_id) + "&keyword=" +
                          weread_percent_encode(keyword) +
                          "&maxIdx=0&count=30&fragmentSize=100&onlyCount=0";
        auto r = http_.get(url);
        Json j;
        if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
            int ec = j["errCode"].as_int(0);
            if (ec == 0) ec = j["errcode"].as_int(0);
            if (ec == -2012) {
                HttpClient anon;
                r = anon.get(url);
                if (r.ok()) Json::parse(r.body, j);
            }
            if (j.is_object() && j["result"].is_array()) {
                online_ok = true;
                for (const auto& item : j["result"].as_array()) {
                    if (!item.is_object()) continue;
                    BookSearchHit h;
                    h.chapter_uid = item["chapterUid"].as_int(0);
                    auto it = ch_titles.find(h.chapter_uid);
                    h.chapter_title = (it != ch_titles.end()) ? it->second : ("第" + std::to_string(h.chapter_uid) + "章");
                    h.snippet = clean_snippet(item["abstract"].as_string());
                    h.char_offset = item["keywordStart"].as_int(item["absStart"].as_int(0));
                    h.keyword = keyword;
                    if (!h.snippet.empty() && h.chapter_uid > 0) {
                        out.push_back(std::move(h));
                    }
                }
            }
        }
    }

    // 2. Local offline fallback (or MP articles): scan all locally cached chapters cleanly
    if (!online_ok) {
        auto utf8_safe_back = [](const std::string& s, size_t pos, size_t bytes) -> size_t {
            size_t p = (pos > bytes) ? (pos - bytes) : 0;
            while (p < pos && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) ++p;
            return p;
        };
        auto utf8_safe_fwd = [](const std::string& s, size_t pos, size_t bytes) -> size_t {
            size_t p = std::min(s.size(), pos + bytes);
            while (p < s.size() && (static_cast<unsigned char>(s[p]) & 0xC0) == 0x80) ++p;
            return p;
        };

        for (const auto& ch : chapters) {
            if (out.size() >= 30) break;
            std::string path = chapter_cache_path(book_id, ch.chapter_uid, ch.review_id);
            std::ifstream ifs(path);
            if (!ifs.is_open()) continue;
            std::ostringstream ss;
            ss << ifs.rdbuf();
            std::string html = ss.str();
            if (html.empty()) continue;

            auto blocks = Paginator::html_to_blocks(html, book_id);
            size_t offset_acc = 0;
            for (const auto& blk : blocks) {
                if (out.size() >= 30) break;
                if (blk.kind != ContentBlock::Kind::Paragraph || blk.text.empty()) continue;
                size_t found = blk.text.find(keyword);
                if (found != std::string::npos) {
                    size_t sb = utf8_safe_back(blk.text, found, 36);
                    size_t se = utf8_safe_fwd(blk.text, found + keyword.size(), 90);
                    BookSearchHit h;
                    h.chapter_uid = ch.chapter_uid;
                    h.chapter_title = ch.title;
                    h.snippet = (sb > 0 ? "..." : "") + clean_snippet(blk.text.substr(sb, se - sb)) +
                                (se < blk.text.size() ? "..." : "");
                    h.char_offset = static_cast<int>(offset_acc + found);
                    h.keyword = keyword;
                    out.push_back(std::move(h));
                }
                offset_acc += blk.text.size();
            }
        }
        if (out.empty() && err && book_id.rfind("MP_", 0) != 0) {
            *err = "离线模式：仅在已缓存章节中搜索，未找到匹配内容";
        }
    }
    return true;
}

bool WeReadApi::fetch_book_notes(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                                 std::vector<BookNoteItem>& out, std::string* err) {
    out.clear();
    if (book_id.empty()) return false;

    std::map<int, std::string> ch_titles;
    std::map<int, int> ch_order;
    for (size_t i = 0; i < chapters.size(); ++i) {
        ch_titles[chapters[i].chapter_uid] = chapters[i].title;
        ch_order[chapters[i].chapter_uid] = static_cast<int>(i);
    }

    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    std::string cache_path = dir + "/notes.json";

    auto fetch_json = [&](const std::string& url, Json& parsed) -> bool {
        auto r = http_.get(url);
        if (!r.ok() || !Json::parse(r.body, parsed) || !parsed.is_object()) return false;
        int ec = parsed["errCode"].as_int(0);
        if (ec == 0) ec = parsed["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.get(url);
            if (!r.ok() || !Json::parse(r.body, parsed) || !parsed.is_object()) return false;
            ec = parsed["errCode"].as_int(0);
            if (ec == 0) ec = parsed["errcode"].as_int(0);
        }
        return ec == 0;
    };

    std::string enc_id = weread_percent_encode(book_id);
    bool any_net = false;
    bool bm_ok = false;

    auto parse_range_start = [](const std::string& range_str) -> int {
        if (range_str.empty()) return -1;
        char* endp = nullptr;
        long v = std::strtol(range_str.c_str(), &endp, 10);
        if (endp == range_str.c_str() || v < 0) return -1;
        return static_cast<int>(v);
    };

    // 1. Fetch user's thoughts / comments (我的想法) FIRST!
    // WeRead's /web/review/list properly returns errCode=-2012 when wr_skey expires,
    // triggering try_renew_session() BEFORE we call /web/book/bookmarklist
    // (which silently returns HTTP 200 "{}" instead of -2012 on an expired session!).
    Json rev_j;
    if (fetch_json("https://weread.qq.com/web/review/list?bookId=" + enc_id +
                   "&listType=11&mine=1&synckey=0", rev_j)) {
        any_net = true;
        if (rev_j["reviews"].is_array()) {
            for (const auto& entry : rev_j["reviews"].as_array()) {
                if (!entry.is_object()) continue;
                const Json& rev = entry["review"].is_object() ? entry["review"] : entry;
                std::string content = rev["content"].as_string();
                std::string abs = rev["abstract"].as_string();
                if (content.empty() && abs.empty()) continue;
                BookNoteItem n;
                n.bookmark_id = entry["reviewId"].as_string();
                if (n.bookmark_id.empty()) n.bookmark_id = rev["reviewId"].as_string();
                n.chapter_uid = rev["chapterUid"].as_int(0);
                n.chapter_title = rev["chapterTitle"].as_string();
                if (n.chapter_title.empty()) {
                    auto it = ch_titles.find(n.chapter_uid);
                    if (it != ch_titles.end()) n.chapter_title = it->second;
                }
                n.mark_text = std::move(abs);
                n.thought = std::move(content);
                n.range_start = parse_range_start(rev["range"].as_string());
                n.create_time = rev["createTime"].as_int64(0);
                auto read_count = [](const Json& a, const Json& b, const char* k1, const char* k2) -> int {
                    if (a[k1].is_number()) return a[k1].as_int(0);
                    if (a[k2].is_number()) return a[k2].as_int(0);
                    if (b[k1].is_number()) return b[k1].as_int(0);
                    if (b[k2].is_number()) return b[k2].as_int(0);
                    return 0;
                };
                n.likes_count = std::max(0, read_count(entry, rev, "likesCount", "likeCount"));
                n.comments_count = std::max(0, read_count(entry, rev, "commentsCount", "commentCount"));
                out.push_back(std::move(n));
            }
        }
    }

    // 2. Fetch user's highlights (划线)
    // CRITICAL: WeRead's /web/book/bookmarklist rejects Referer: https://weread.qq.com/ (returns "{}")!
    // Must pass the book reader Referer: https://weread.qq.com/web/reader/<hash_id>.
    std::map<std::string, std::string> bm_hdrs = {
        {"Referer", "https://weread.qq.com/web/reader/" + weread_hash_id(book_id)}
    };
    auto unwrap_bm = [](const Json& j) -> const Json& {
        if (j["updated"].is_array()) return j;
        if (j["data"].is_object() && j["data"]["updated"].is_array()) return j["data"];
        if (j["result"].is_object() && j["result"]["updated"].is_array()) return j["result"];
        return j;
    };
    auto fetch_bookmarks = [&](const std::string& url, Json& out_j) -> bool {
        auto r = http_.get(url, bm_hdrs);
        if (!r.ok() || !Json::parse(r.body, out_j) || !out_j.is_object()) {
            log_warn("WeReadApi", "bookmarklist HTTP " + std::to_string(r.status_code) +
                     " body=" + r.body.substr(0, 180));
            return false;
        }
        int ec = out_j["errCode"].as_int(0);
        if (ec == 0) ec = out_j["errcode"].as_int(0);
        if ((ec == -2012 || !unwrap_bm(out_j)["updated"].is_array()) && try_renew_session()) {
            r = http_.get(url, bm_hdrs);
            if (!r.ok() || !Json::parse(r.body, out_j) || !out_j.is_object()) return false;
            ec = out_j["errCode"].as_int(0);
            if (ec == 0) ec = out_j["errcode"].as_int(0);
        }
        if (ec != 0 || !unwrap_bm(out_j)["updated"].is_array()) {
            log_warn("WeReadApi", "bookmarklist empty/err ec=" + std::to_string(ec) +
                     " url=" + url + " body=" + r.body.substr(0, 180));
            return false;
        }
        return true;
    };

    Json bm_j;
    if (fetch_bookmarks("https://weread.qq.com/web/book/bookmarklist?bookId=" + enc_id, bm_j) ||
        fetch_bookmarks("https://i.weread.qq.com/book/bookmarklist?bookId=" + enc_id, bm_j)) {
        any_net = true;
        bm_ok = true;
        const Json& payload = unwrap_bm(bm_j);
        if (payload["chapters"].is_array()) {
            for (const auto& ch : payload["chapters"].as_array()) {
                if (!ch.is_object()) continue;
                int cuid = ch["chapterUid"].as_int(0);
                std::string ctitle = ch["title"].as_string();
                if (cuid > 0 && !ctitle.empty() && ch_titles.find(cuid) == ch_titles.end()) {
                    ch_titles[cuid] = ctitle;
                }
            }
        }
        size_t bm_cnt = 0;
        for (const auto& item : payload["updated"].as_array()) {
            if (!item.is_object()) continue;
            // type == 0 is a page bookmark/tab, not a highlight
            if (item["type"].is_number() && item["type"].as_int(1) == 0) continue;
            std::string txt = item["markText"].as_string();
            if (txt.empty()) continue;
            BookNoteItem n;
            n.bookmark_id = item["bookmarkId"].as_string();
            n.chapter_uid = item["chapterUid"].as_int(0);
            n.chapter_title = item["chapterName"].as_string();
            if (n.chapter_title.empty()) {
                auto it = ch_titles.find(n.chapter_uid);
                if (it != ch_titles.end()) n.chapter_title = it->second;
            }
            n.mark_text = std::move(txt);
            n.range_start = parse_range_start(item["range"].as_string());
            n.create_time = item["createTime"].as_int64(0);
            out.push_back(std::move(n));
            ++bm_cnt;
        }
        log_info("WeReadApi", "bookmarklist loaded " + std::to_string(bm_cnt) + " highlights for " + book_id);
    }

    if (any_net) {
        // Preserve any local-only unsynced notes (or cached highlights if bookmarklist endpoint failed)
        std::ifstream prev_ifs(cache_path);
        if (prev_ifs.is_open()) {
            std::ostringstream pss;
            pss << prev_ifs.rdbuf();
            Json pj;
            if (Json::parse(pss.str(), pj) && pj.is_object() && pj["notes"].is_array()) {
                for (const auto& it : pj["notes"].as_array()) {
                    bool is_local_only = it["bookmarkId"].as_string().empty() && it["thought"].as_string().empty();
                    bool is_cached_highlight = !bm_ok && it["thought"].as_string().empty();
                    if (!is_local_only && !is_cached_highlight) continue;
                    std::string mt = it["markText"].as_string();
                    std::string th = it["thought"].as_string();
                    int cu = it["chapterUid"].as_int(0);
                    bool dup = false;
                    for (const auto& e : out) {
                        if (e.chapter_uid == cu && e.mark_text == mt && e.thought == th) { dup = true; break; }
                    }
                    if (!dup && (!mt.empty() || !th.empty())) {
                        BookNoteItem n;
                        n.bookmark_id = it["bookmarkId"].as_string();
                        n.chapter_uid = cu;
                        n.chapter_title = it["chapterTitle"].as_string();
                        n.mark_text = std::move(mt);
                        n.thought = std::move(th);
                        n.range_start = it["rangeStart"].as_int(-1);
                        n.create_time = it["createTime"].as_int64(0);
                        n.likes_count = it["likesCount"].as_int(0);
                        n.comments_count = it["commentsCount"].as_int(0);
                        out.push_back(std::move(n));
                    }
                }
            }
        }
        std::sort(out.begin(), out.end(), [&](const BookNoteItem& a, const BookNoteItem& b) {
            int oa = ch_order.count(a.chapter_uid) ? ch_order[a.chapter_uid] : 999999;
            int ob = ch_order.count(b.chapter_uid) ? ch_order[b.chapter_uid] : 999999;
            if (oa != ob) return oa < ob;
            if (a.range_start >= 0 && b.range_start >= 0 && a.range_start != b.range_start) {
                return a.range_start < b.range_start;
            }
            return a.create_time < b.create_time;
        });
        save_book_notes(book_id, out);
        log_info("WeReadApi", "Fetched " + std::to_string(out.size()) + " notes/highlights for " + book_id);
        return true;
    }

    // Offline fallback: load cached notes.json
    std::ifstream ifs(cache_path);
    if (ifs.is_open()) {
        std::ostringstream ss;
        ss << ifs.rdbuf();
        Json cj;
        if (Json::parse(ss.str(), cj) && cj.is_object() && cj["notes"].is_array()) {
            for (const auto& it : cj["notes"].as_array()) {
                BookNoteItem n;
                n.bookmark_id = it["bookmarkId"].as_string();
                n.chapter_uid = it["chapterUid"].as_int(0);
                n.chapter_title = it["chapterTitle"].as_string();
                n.mark_text = it["markText"].as_string();
                n.thought = it["thought"].as_string();
                n.range_start = it["rangeStart"].as_int(-1);
                n.create_time = it["createTime"].as_int64(0);
                n.likes_count = it["likesCount"].as_int(0);
                n.comments_count = it["commentsCount"].as_int(0);
                out.push_back(std::move(n));
            }
            return true;
        }
    }

    if (err) *err = "笔记加载失败，请检查网络连接";
    return false;
}

void WeReadApi::save_book_notes(const std::string& book_id, const std::vector<BookNoteItem>& notes) const {
    if (book_id.empty()) return;
    std::string dir = cfg_.cache_dir() + "/" + book_id;
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    std::string cache_path = dir + "/notes.json";
    Json cj = Json::object();
    Json arr = Json::array();
    for (const auto& n : notes) {
        Json it = Json::object();
        it["bookmarkId"] = n.bookmark_id;
        it["chapterUid"] = n.chapter_uid;
        it["chapterTitle"] = n.chapter_title;
        it["markText"] = n.mark_text;
        it["thought"] = n.thought;
        it["rangeStart"] = n.range_start;
        it["createTime"] = n.create_time;
        if (n.likes_count > 0) it["likesCount"] = n.likes_count;
        if (n.comments_count > 0) it["commentsCount"] = n.comments_count;
        arr.push_back(std::move(it));
    }
    cj["notes"] = std::move(arr);
    std::ofstream ofs(cache_path);
    if (ofs.is_open()) ofs << cj.dump();
}

bool WeReadApi::fetch_review_comments(const std::string& review_id,
                                      int& out_likes_count,
                                      int& out_comments_count,
                                      std::vector<ReviewCommentItem>& out_comments,
                                      std::string* err) {
    out_comments.clear();
    if (review_id.empty()) return false;
    if (!http_.has_network_route()) {
        if (err) *err = "离线模式，无法加载评论";
        return false;
    }

    auto fetch_json = [&](const std::string& url, Json& parsed) -> bool {
        auto r = http_.get(url);
        if (!r.ok() || !Json::parse(r.body, parsed) || !parsed.is_object()) return false;
        int ec = parsed["errCode"].as_int(0);
        if (ec == 0) ec = parsed["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.get(url);
            if (!r.ok() || !Json::parse(r.body, parsed) || !parsed.is_object()) return false;
            ec = parsed["errCode"].as_int(0);
            if (ec == 0) ec = parsed["errcode"].as_int(0);
        }
        return ec == 0;
    };

    std::string enc_rid = weread_percent_encode(review_id);
    const std::string urls[] = {
        "https://weread.qq.com/web/review/single?reviewId=" + enc_rid + "&commentsCount=30&likesCount=10",
        "https://i.weread.qq.com/review/single?reviewId=" + enc_rid + "&commentsCount=30&likesCount=10",
        "https://weread.qq.com/web/review/comments?reviewId=" + enc_rid + "&count=30&maxIdx=0"
    };

    Json j;
    bool ok = false;
    for (const auto& u : urls) {
        if (fetch_json(u, j)) {
            ok = true;
            break;
        }
    }
    if (!ok) {
        if (err) *err = "评论加载失败";
        return false;
    }

    const Json& root = j["data"].is_object() ? j["data"] : j;
    const Json& rev = root["review"].is_object() ? root["review"] : root;

    auto read_count = [](const Json& a, const Json& b, const char* k1, const char* k2, int fallback) -> int {
        if (a[k1].is_number()) return std::max(0, a[k1].as_int(fallback));
        if (a[k2].is_number()) return std::max(0, a[k2].as_int(fallback));
        if (b[k1].is_number()) return std::max(0, b[k1].as_int(fallback));
        if (b[k2].is_number()) return std::max(0, b[k2].as_int(fallback));
        return fallback;
    };
    out_likes_count = read_count(root, rev, "likesCount", "likeCount", out_likes_count);
    out_comments_count = read_count(root, rev, "commentsCount", "commentCount", out_comments_count);

    const Json* arr_ptr = nullptr;
    if (root["comments"].is_array()) arr_ptr = &root["comments"];
    else if (rev["comments"].is_array()) arr_ptr = &rev["comments"];
    else if (root["commentList"].is_array()) arr_ptr = &root["commentList"];

    if (arr_ptr) {
        for (const auto& c : arr_ptr->as_array()) {
            if (!c.is_object()) continue;
            const Json& item = c["comment"].is_object() ? c["comment"] : c;
            std::string content = item["content"].as_string();
            if (content.empty()) continue;

            ReviewCommentItem rc;
            if (item["author"].is_object()) rc.author_name = item["author"]["name"].as_string();
            if (rc.author_name.empty() && c["author"].is_object()) rc.author_name = c["author"]["name"].as_string();
            if (rc.author_name.empty()) rc.author_name = item["authorName"].as_string();
            if (rc.author_name.empty()) rc.author_name = item["nickName"].as_string();
            if (rc.author_name.empty()) rc.author_name = "书友";

            if (item["replyAuthor"].is_object()) rc.reply_to_name = item["replyAuthor"]["name"].as_string();
            else if (item["toUser"].is_object()) rc.reply_to_name = item["toUser"]["name"].as_string();

            rc.content = std::move(content);
            rc.create_time = item["createTime"].as_int64(0);
            out_comments.push_back(std::move(rc));
        }
    }
    if (out_comments_count < static_cast<int>(out_comments.size())) {
        out_comments_count = static_cast<int>(out_comments.size());
    }
    return true;
}

bool WeReadApi::fetch_page_bookmarks(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                                     std::vector<PageBookmarkItem>& out, std::string* err) {
    out.clear();
    if (book_id.empty() || !http_.has_network_route()) return false;

    std::map<int, std::string> ch_titles;
    for (const auto& ch : chapters) ch_titles[ch.chapter_uid] = ch.title;

    auto parse_range_start = [](const std::string& range) -> int {
        size_t dash = range.find('-');
        std::string first = (dash == std::string::npos) ? range : range.substr(0, dash);
        return first.empty() ? 0 : std::atoi(first.c_str());
    };
    auto unwrap_bm = [](const Json& j) -> const Json& {
        if (j["updated"].is_array()) return j;
        if (j["data"].is_object() && j["data"]["updated"].is_array()) return j["data"];
        return j;
    };

    std::string enc_id;
    for (unsigned char c : book_id) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            enc_id.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            enc_id += buf;
        }
    }
    std::map<std::string, std::string> bm_headers = {{"Referer", ""}};
    auto try_get = [&](const std::string& url, Json& out_j) -> bool {
        auto r = http_.get(url, bm_headers);
        if (!r.ok()) return false;
        if (!Json::parse(r.body, out_j) || !out_j.is_object()) return false;
        int ec = out_j["errCode"].as_int(0);
        if (ec == 0) ec = out_j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.get(url, bm_headers);
            if (!r.ok() || !Json::parse(r.body, out_j) || !out_j.is_object()) return false;
            ec = out_j["errCode"].as_int(0);
            if (ec == 0) ec = out_j["errcode"].as_int(0);
        }
        return ec == 0 && unwrap_bm(out_j)["updated"].is_array();
    };

    Json bm_j;
    if (!try_get("https://weread.qq.com/web/book/bookmarklist?bookId=" + enc_id, bm_j) &&
        !try_get("https://i.weread.qq.com/book/bookmarklist?bookId=" + enc_id, bm_j)) {
        if (err) *err = "获取云端书签失败";
        return false;
    }

    const Json& payload = unwrap_bm(bm_j);
    if (payload["chapters"].is_array()) {
        for (const auto& ch : payload["chapters"].as_array()) {
            if (!ch.is_object()) continue;
            int cuid = ch["chapterUid"].as_int(0);
            std::string ctitle = ch["title"].as_string();
            if (cuid > 0 && !ctitle.empty() && ch_titles.find(cuid) == ch_titles.end()) {
                ch_titles[cuid] = ctitle;
            }
        }
    }

    for (const auto& item : payload["updated"].as_array()) {
        if (!item.is_object()) continue;
        // type == 0 is a page bookmark (not a text highlight)
        if (!item["type"].is_number() || item["type"].as_int(1) != 0) continue;
        PageBookmarkItem bm;
        bm.bookmark_id = item["bookmarkId"].as_string();
        bm.chapter_uid = item["chapterUid"].as_int(0);
        bm.char_offset = parse_range_start(item["range"].as_string());
        bm.chapter_title = item["chapterName"].as_string();
        if (bm.chapter_title.empty()) {
            auto it = ch_titles.find(bm.chapter_uid);
            if (it != ch_titles.end()) bm.chapter_title = it->second;
        }
        bm.snippet = item["markText"].as_string();
        bm.created_at = item["createTime"].as_int64(0);
        if (bm.chapter_uid > 0) out.push_back(std::move(bm));
    }
    log_info("WeReadApi", "Fetched " + std::to_string(out.size()) + " cloud page bookmarks for " + book_id);
    return true;
}

bool WeReadApi::add_page_bookmark(const std::string& book_id, int chapter_uid, int chapter_idx, int64_t book_version,
                                  int char_offset, const std::string& snippet,
                                  std::string& out_bookmark_id, std::string* err) {
    out_bookmark_id.clear();
    if (book_id.empty() || chapter_uid <= 0 || !http_.has_network_route()) return false;

    std::string safe_text = snippet.empty() ? "书签" : snippet;
    Json req = Json::object();
    req["bookId"] = book_id;
    req["chapterUid"] = chapter_uid;
    req["chapterIdx"] = chapter_idx;
    req["bookVersion"] = book_version;
    req["type"] = 0;
    req["style"] = 0;
    req["colorStyle"] = 0;
    int off = std::max(0, char_offset);
    req["range"] = std::to_string(off) + "-" + std::to_string(off + 1);
    req["markText"] = base64_encode(safe_text);
    std::string payload = req.dump();

    auto r = http_.post_json("https://weread.qq.com/web/book/addBookmark", payload);
    Json j;
    if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.post_json("https://weread.qq.com/web/book/addBookmark", payload);
            if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
                if (err) *err = "书签同步失败";
                return false;
            }
        }
        std::string bid = j["bookmarkId"].as_string();
        if (!bid.empty() || j["succ"].as_int(0) == 1) {
            out_bookmark_id = bid;
            log_info("WeReadApi", "Synced cloud page bookmark id=" + out_bookmark_id + " ch=" + std::to_string(chapter_uid));
            return true;
        }
        log_warn("WeReadApi", "addBookmark(type=0) failed: " + r.body.substr(0, 200));
        if (err) *err = j["errMsg"].as_string("书签同步失败");
        return false;
    }
    if (err) *err = "书签同步失败（网络异常）";
    return false;
}

bool WeReadApi::add_bookmark(const std::string& book_id, int chapter_uid, int chapter_idx, int64_t book_version,
                             int start_offset, int end_offset, const std::string& mark_text,
                             std::string& out_bookmark_id, std::string* err) {
    out_bookmark_id.clear();
    if (book_id.empty() || mark_text.empty()) return false;

    // WeRead /web/book/addBookmark requires Base64-encoded markText!
    Json req = Json::object();
    req["bookId"] = book_id;
    req["chapterUid"] = chapter_uid;
    req["chapterIdx"] = chapter_idx;
    req["bookVersion"] = book_version;
    req["type"] = 1;
    req["style"] = 1;
    req["colorStyle"] = 1;
    req["range"] = std::to_string(std::max(0, start_offset)) + "-" +
                   std::to_string(std::max(start_offset + 1, end_offset));
    req["markText"] = base64_encode(mark_text);
    std::string payload = req.dump();

    auto r = http_.post_json("https://weread.qq.com/web/book/addBookmark", payload);
    Json j;
    if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.post_json("https://weread.qq.com/web/book/addBookmark", payload);
            if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
                if (err) *err = "划线同步失败";
                return false;
            }
        }
        std::string bid = j["bookmarkId"].as_string();
        if (!bid.empty() || j["succ"].as_int(0) == 1) {
            out_bookmark_id = bid;
            log_info("WeReadApi", "Added bookmark id=" + out_bookmark_id + " ch=" + std::to_string(chapter_uid));
            return true;
        }
        log_warn("WeReadApi", "addBookmark failed: " + r.body.substr(0, 200));
        if (err) *err = j["errMsg"].as_string("划线同步失败");
        return false;
    }
    log_warn("WeReadApi", "addBookmark HTTP " + std::to_string(r.status_code));
    if (err) *err = "划线同步失败（网络异常）";
    return false;
}

bool WeReadApi::add_review(const std::string& book_id, int chapter_uid, int64_t book_version,
                           int start_offset, int end_offset, const std::string& abstract_text,
                           const std::string& thought_text, std::string& out_review_id,
                           std::string* err) {
    out_review_id.clear();
    if (book_id.empty() || thought_text.empty()) return false;

    Json req = Json::object();
    req["bookId"] = book_id;
    req["chapterUid"] = chapter_uid;
    req["bookVersion"] = book_version;
    req["type"] = 1;
    req["content"] = thought_text;
    if (!abstract_text.empty()) req["abstract"] = abstract_text;
    req["range"] = std::to_string(std::max(0, start_offset)) + "-" +
                   std::to_string(std::max(start_offset + 1, end_offset));
    std::string payload = req.dump();

    auto r = http_.post_json("https://weread.qq.com/web/review/add", payload);
    Json j;
    if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.post_json("https://weread.qq.com/web/review/add", payload);
            if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
                if (err) *err = "想法发布失败";
                return false;
            }
        }
        std::string rid = j["reviewId"].as_string();
        if (rid.empty() && j["review"].is_object()) rid = j["review"]["reviewId"].as_string();
        if (!rid.empty() || j["succ"].as_int(0) == 1 ||
            (j["errCode"].as_int(0) == 0 && j["errcode"].as_int(0) == 0 && !r.body.empty())) {
            out_review_id = rid;
            log_info("WeReadApi", "Added thought/review id=" + out_review_id + " ch=" + std::to_string(chapter_uid));
            return true;
        }
        log_warn("WeReadApi", "addReview failed: " + r.body.substr(0, 200));
        if (err) *err = j["errMsg"].as_string("想法发布失败");
        return false;
    }
    if (err) *err = "想法发布失败（网络异常）";
    return false;
}

bool WeReadApi::remove_bookmark(const std::string& bookmark_id, std::string* err) {
    if (bookmark_id.empty()) return false;
    Json req = Json::object();
    req["bookmarkId"] = bookmark_id;
    std::string payload = req.dump();

    auto r = http_.post_json("https://weread.qq.com/web/book/removeBookmark", payload);
    Json j;
    if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.post_json("https://weread.qq.com/web/book/removeBookmark", payload);
            if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
                if (err) *err = "删除划线失败";
                return false;
            }
        }
        if (j["succ"].as_int(0) == 1 || (j["errCode"].as_int(0) == 0 && j["errcode"].as_int(0) == 0)) {
            log_info("WeReadApi", "Removed bookmark id=" + bookmark_id);
            return true;
        }
        if (err) *err = j["errMsg"].as_string("删除划线失败");
        return false;
    }
    if (err) *err = "删除划线失败（网络异常）";
    return false;
}

bool WeReadApi::remove_review(const std::string& review_id, std::string* err) {
    if (review_id.empty()) return false;
    Json req = Json::object();
    req["reviewId"] = review_id;
    std::string payload = req.dump();

    auto r = http_.post_json("https://weread.qq.com/web/review/delete", payload);
    Json j;
    if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
        int ec = j["errCode"].as_int(0);
        if (ec == 0) ec = j["errcode"].as_int(0);
        if (ec == -2012 && try_renew_session()) {
            r = http_.post_json("https://weread.qq.com/web/review/delete", payload);
            if (!r.ok() || !Json::parse(r.body, j) || !j.is_object()) {
                if (err) *err = "删除想法失败";
                return false;
            }
        }
        if (j["succ"].as_int(0) == 1 || (j["errCode"].as_int(0) == 0 && j["errcode"].as_int(0) == 0)) {
            log_info("WeReadApi", "Removed review/thought id=" + review_id);
            return true;
        }
        if (err) *err = j["errMsg"].as_string("删除想法失败");
        return false;
    }
    if (err) *err = "删除想法失败（网络异常）";
    return false;
}

bool WeReadApi::add_to_shelf(const std::string& book_id, std::string* err) {
    Json req = Json::object();
    Json ids = Json::array();
    ids.push_back(book_id);
    req["bookIds"] = std::move(ids);
    std::string payload = req.dump();

    // Primary WeRead Web endpoint is /mp/shelf/addToShelf (fallback to /web/shelf/addToShelf)
    const char* endpoints[2] = {
        "https://weread.qq.com/mp/shelf/addToShelf",
        "https://weread.qq.com/web/shelf/addToShelf"
    };
    std::string last_err = "加入书架失败";
    for (const char* url : endpoints) {
        auto r = http_.post_json(url, payload);
        if (!r.ok()) {
            last_err = "加入书架失败: " + (r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
            continue;
        }
        Json j;
        if (Json::parse(r.body, j) && j.is_object()) {
            int code = j["errCode"].as_int(j["errcode"].as_int(0));
            if (code == -2012 && try_renew_session()) {
                r = http_.post_json(url, payload);
                if (r.ok() && Json::parse(r.body, j) && j.is_object()) {
                    code = j["errCode"].as_int(j["errcode"].as_int(0));
                }
            }
            if (code == 0) {
                log_info("WeReadApi", "Added book " + book_id + " to bookshelf via " + std::string(url));
                return true;
            }
            std::string msg = j["errMsg"].as_string(j["errmsg"].as_string(""));
            last_err = "加入书架失败 (" + std::to_string(code) + (msg.empty() ? ")" : (": " + msg + ")"));
        } else {
            // Empty/plain 200 OK
            log_info("WeReadApi", "Added book " + book_id + " to bookshelf via " + std::string(url));
            return true;
        }
    }
    if (err) *err = last_err;
    return false;
}

bool WeReadApi::fetch_user_profile(UserProfile& out, std::string* err, bool prefer_cache) {
    std::string vid = http_.get_cookie("wr_vid");
    std::string cache_file = cfg_.data_dir + "/profile_cache.json";
    std::string raw_json;
    bool from_cache = false;

    if (prefer_cache) {
        std::ifstream ifs(cache_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            raw_json = ss.str();
            from_cache = !raw_json.empty();
        }
    }

    if (raw_json.empty() && !vid.empty()) {
        std::string url = "https://weread.qq.com/web/user?userVid=" + vid;
        auto r = http_.get(url);
        if (r.ok()) {
            Json probe;
            if (Json::parse(r.body, probe) && probe.is_object() &&
                (probe["errCode"].as_int(0) == -2012 || probe["errcode"].as_int(0) == -2012)) {
                if (try_renew_session()) {
                    r = http_.get(url);
                }
            }
            if (r.ok()) raw_json = r.body;
        }
    }

    if (raw_json.empty()) {
        std::ifstream ifs(cache_file);
        if (ifs.is_open()) {
            std::ostringstream ss;
            ss << ifs.rdbuf();
            raw_json = ss.str();
            from_cache = !raw_json.empty();
        }
    }

    if (raw_json.empty()) {
        out.user_vid = vid;
        out.name = vid.empty() ? "微信读书用户" : ("用户 " + vid);
        if (err) *err = "无法获取用户信息";
        return false;
    }

    Json j;
    if (!Json::parse(raw_json, j) || !j.is_object()) {
        out.user_vid = vid;
        out.name = "微信读书用户";
        return false;
    }
    if (!from_cache) {
        std::ofstream ofs(cache_file);
        if (ofs.is_open()) ofs << raw_json;
    }

    out.user_vid = j["userVid"].is_number() ? std::to_string(j["userVid"].as_int64())
                                            : j["userVid"].as_string(vid);
    out.name = j["name"].as_string(vid.empty() ? "微信读书用户" : ("用户 " + vid));
    out.avatar_url = j["avatar"].as_string();
    out.location = j["location"].as_string();
    if (j["medalInfo"].is_object()) {
        out.medal_title = j["medalInfo"]["title"].as_string();
    }

    // Fetch membership status from /web/pay/memberCardSummary?pf=web
    out.is_paying_member = false;
    out.is_trial_member = false;
    out.member_remain_days = 0;
    out.member_label.clear();
    auto mr = http_.get("https://weread.qq.com/web/pay/memberCardSummary?pf=web");
    if (mr.ok()) {
        Json mj;
        if (Json::parse(mr.body, mj) && mj.is_object()) {
            if (mj["errCode"].as_int(0) == -2012 || mj["errcode"].as_int(0) == -2012) {
                if (try_renew_session()) {
                    mr = http_.get("https://weread.qq.com/web/pay/memberCardSummary?pf=web");
                    if (mr.ok()) Json::parse(mr.body, mj);
                }
            }
            if (mj.is_object() && mj["errCode"].as_int(0) == 0 && mj["errcode"].as_int(0) == 0) {
                int64_t paying_sec = mj["payingRemainTime"].as_int64(0);
                int64_t remain_sec = mj["remainTime"].as_int64(0);
                int64_t free_sec   = mj["freeCardRemainTime"].as_int64(0);
                int64_t exp_time   = mj["expiredTime"].as_int64(0);
                int is_paying      = mj["isPaying"].as_int(0);
                int64_t now        = static_cast<int64_t>(std::time(nullptr));
                if (remain_sec <= 0 && exp_time > now) remain_sec = exp_time - now;

                if (is_paying > 0 || paying_sec > 0) {
                    out.is_paying_member = true;
                    int64_t sec = (paying_sec > 0) ? paying_sec : remain_sec;
                    out.member_remain_days = static_cast<int>((sec + 86399) / 86400);
                    out.member_label = (out.member_remain_days > 0)
                        ? ("付费会员 · 剩" + std::to_string(out.member_remain_days) + "天")
                        : "付费会员";
                } else if (remain_sec > 0 || free_sec > 0) {
                    out.is_trial_member = true;
                    int64_t sec = (free_sec > 0) ? free_sec : remain_sec;
                    out.member_remain_days = static_cast<int>((sec + 86399) / 86400);
                    out.member_label = (out.member_remain_days > 0)
                        ? ("体验卡 · 剩" + std::to_string(out.member_remain_days) + "天")
                        : "体验卡会员";
                } else {
                    out.member_label = "非会员";
                }
            }
        }
    }
    return true;
}

bool WeReadApi::fetch_avatar(const std::string& user_vid, const std::string& avatar_url,
                             std::string& out_local_path) {
    if (avatar_url.empty()) return false;
    std::string dir = cfg_.cache_dir() + "/covers";
    mkdir(cfg_.cache_dir().c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    std::string path = dir + "/avatar_" + (user_vid.empty() ? "me" : user_vid) + ".img";
    if (file_nonempty(path)) {
        out_local_path = path;
        return true;
    }
    auto r = http_.get(avatar_url);
    if (!r.ok() || r.body.size() < 128) return false;
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs.is_open()) return false;
    ofs.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
    if (!ofs.good()) return false;
    out_local_path = path;
    return true;
}

void WeReadApi::clear_runtime_cache() {
    std::lock_guard<std::mutex> lk(psvts_mu_);
    psvts_cache_.clear();
}

namespace {
int remove_dir_contents(const std::string& dir_path, bool remove_self) {
    int count = 0;
    DIR* dp = ::opendir(dir_path.c_str());
    if (!dp) return 0;
    while (struct dirent* ent = ::readdir(dp)) {
        std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        std::string full = dir_path + "/" + name;
        struct stat st{};
        if (::stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            count += remove_dir_contents(full, true);
        } else {
            if (std::remove(full.c_str()) == 0) ++count;
        }
    }
    ::closedir(dp);
    if (remove_self) ::rmdir(dir_path.c_str());
    return count;
}

int64_t calc_dir_bytes(const std::string& dir_path) {
    int64_t total = 0;
    DIR* dp = ::opendir(dir_path.c_str());
    if (!dp) return 0;
    while (struct dirent* ent = ::readdir(dp)) {
        std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        std::string full = dir_path + "/" + name;
        struct stat st{};
        if (::stat(full.c_str(), &st) == 0) {
            if (S_ISDIR(st.st_mode)) total += calc_dir_bytes(full);
            else total += static_cast<int64_t>(st.st_size);
        }
    }
    ::closedir(dp);
    return total;
}
} // namespace

int WeReadApi::clear_book_cache(const std::string& book_id) {
    if (book_id.empty()) return 0;
    {
        std::lock_guard<std::mutex> lk(psvts_mu_);
        psvts_cache_.erase(book_id);
    }
    std::string book_dir = cfg_.cache_dir() + "/" + book_id;
    int removed = remove_dir_contents(book_dir, true);
    log_info("WeReadApi", "Cleared cache for book " + book_id + ": removed " + std::to_string(removed) + " files");
    return removed;
}

int WeReadApi::clear_all_book_cache() {
    clear_runtime_cache();
    int removed = remove_dir_contents(cfg_.cache_dir(), false);
    mkdir(cfg_.cache_dir().c_str(), 0755);
    log_info("WeReadApi", "Cleared book cache: removed " + std::to_string(removed) + " files");
    return removed;
}

namespace {
std::vector<int> parse_semver_parts(const std::string& tag) {
    std::vector<int> v;
    size_t i = 0;
    while (i < tag.size() && !std::isdigit(static_cast<unsigned char>(tag[i]))) ++i;
    while (i < tag.size()) {
        int num = 0;
        bool any = false;
        while (i < tag.size() && std::isdigit(static_cast<unsigned char>(tag[i]))) {
            num = num * 10 + (tag[i] - '0');
            any = true;
            ++i;
        }
        if (any) v.push_back(num);
        if (i < tag.size() && tag[i] == '.') ++i;
        else break;
    }
    while (v.size() < 3) v.push_back(0);
    return v;
}

bool is_newer_version(const std::string& cur_tag, const std::string& remote_tag) {
    auto a = parse_semver_parts(cur_tag);
    auto b = parse_semver_parts(remote_tag);
    for (size_t i = 0; i < 3; ++i) {
        if (b[i] != a[i]) return b[i] > a[i];
    }
    return false;
}

#if __has_include("core/builtin_token.inc")
#include "core/builtin_token.inc"
#else
static constexpr uint8_t kBuiltinGhTok[] = {0};
static constexpr size_t kBuiltinGhTokLen = 0;
#endif

std::string get_effective_github_token(const AppConfig& cfg) {
    if (!cfg.github_token.empty()) return cfg.github_token;
    if (kBuiltinGhTokLen == 0) return {};
    std::string out;
    out.resize(kBuiltinGhTokLen);
    for (size_t i = 0; i < kBuiltinGhTokLen; ++i) {
        out[i] = static_cast<char>(kBuiltinGhTok[i] ^ static_cast<uint8_t>((0x5A + i * 13) & 0xFF));
    }
    return out;
}
} // namespace

bool WeReadApi::check_app_update(const std::string& current_version, UpdateInfo& out, std::string* err) {
    out = UpdateInfo{};
    std::string gh_token = get_effective_github_token(cfg_);
    std::map<std::string, std::string> hdrs = {
        {"User-Agent", "weread4kindle"},
        {"Accept", "application/vnd.github+json"}
    };
    if (!gh_token.empty()) {
        hdrs["Authorization"] = "Bearer " + gh_token;
    }

    auto r = http_.get("https://api.github.com/repos/xinli6/weread4kindle/releases/latest", hdrs);
    if (!r.ok()) {
        if (r.status_code == 404 || r.status_code == 401 || r.status_code == 403) {
            if (err) *err = gh_token.empty()
                ? "检查失败（私有仓库请在 config.json 配置 github_token）"
                : "GitHub 鉴权失败，请检查 github_token";
        } else {
            if (err) *err = "检查更新失败，请检查网络 (" +
                            (r.error.empty() ? std::to_string(r.status_code) : r.error) + ")";
        }
        return false;
    }

    Json j;
    if (!Json::parse(r.body, j) || !j.is_object()) {
        if (err) *err = "更新响应解析失败";
        return false;
    }
    out.tag_name = j["tag_name"].as_string();
    out.title = j["name"].as_string();
    if (out.tag_name.empty()) {
        if (err) *err = "未找到可用发布版本";
        return false;
    }

    if (j["assets"].is_array()) {
        for (const auto& a : j["assets"].as_array()) {
            if (!a.is_object()) continue;
            std::string name = a["name"].as_string();
            if (name.size() > 4 && name.substr(name.size() - 4) == ".zip") {
                out.asset_name = name;
                out.download_url = a["browser_download_url"].as_string();
                out.asset_api_url = a["url"].as_string();
                out.size_bytes = a["size"].as_int64(0);
                break;
            }
        }
    }
    out.has_update = is_newer_version(current_version, out.tag_name) &&
                     (!out.download_url.empty() || !out.asset_api_url.empty());
    log_info("WeReadApi", "Update check: current=" + current_version + " latest=" + out.tag_name +
             " has_update=" + (out.has_update ? "1" : "0"));
    return true;
}

bool WeReadApi::install_app_update(const UpdateInfo& info,
                                   const HttpClient::ProgressCb& progress_cb,
                                   std::string* err) {
    if (info.download_url.empty() && info.asset_api_url.empty()) {
        if (err) *err = "缺少安装包下载地址";
        return false;
    }

    std::string zip_tmp = cfg_.data_dir + "/update.zip.tmp";
    std::string dl_url;
    std::map<std::string, std::string> dl_hdrs;
    std::string gh_token = get_effective_github_token(cfg_);
    if (!gh_token.empty() && !info.asset_api_url.empty()) {
        dl_url = info.asset_api_url;
        dl_hdrs["Authorization"] = "Bearer " + gh_token;
        dl_hdrs["Accept"] = "application/octet-stream";
    } else {
        dl_url = cfg_.update_mirror.empty() ? info.download_url : (cfg_.update_mirror + info.download_url);
    }

    if (!http_.download_file(dl_url, zip_tmp, progress_cb, err, dl_hdrs)) {
        return false;
    }

    std::string bin_dir = "/mnt/us/extensions/weread4kindle/bin";
    struct stat st{};
    if (::stat(bin_dir.c_str(), &st) != 0) {
        bin_dir = cfg_.data_dir + "/ota_bin";
        mkdir(bin_dir.c_str(), 0755);
    }

    std::string new_bin = bin_dir + "/weread4kindle.new";
    std::string dst_bin = bin_dir + "/weread4kindle";
    std::string zerr;
    bool ok = extract_zip_entry(
        zip_tmp,
        [](const std::string& fn) {
            return fn == "extensions/weread4kindle/bin/weread4kindle" ||
                   (fn.size() >= 18 && fn.substr(fn.size() - 18) == "/bin/weread4kindle");
        },
        new_bin, &zerr);
    if (!ok) {
        std::remove(zip_tmp.c_str());
        if (err) *err = "解压主程序失败: " + zerr;
        return false;
    }

    struct stat nst{};
    bool valid_elf = false;
    if (::stat(new_bin.c_str(), &nst) == 0 && nst.st_size > 200000) {
        FILE* f = std::fopen(new_bin.c_str(), "rb");
        if (f) {
            uint8_t magic[4] = {};
            if (std::fread(magic, 1, 4, f) == 4 &&
                magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F') {
                valid_elf = true;
            }
            std::fclose(f);
        }
    }
    if (!valid_elf) {
        std::remove(new_bin.c_str());
        std::remove(zip_tmp.c_str());
        if (err) *err = "安装包校验失败（非有效程序文件）";
        return false;
    }

    ::chmod(new_bin.c_str(), 0755);
    if (std::rename(new_bin.c_str(), dst_bin.c_str()) != 0) {
        std::remove(new_bin.c_str());
        std::remove(zip_tmp.c_str());
        if (err) *err = "替换主程序失败";
        return false;
    }

    std::string new_sh = bin_dir + "/start.sh.new";
    std::string dst_sh = bin_dir + "/start.sh";
    if (extract_zip_entry(
            zip_tmp,
            [](const std::string& fn) {
                return fn == "extensions/weread4kindle/bin/start.sh" ||
                       (fn.size() >= 13 && fn.substr(fn.size() - 13) == "/bin/start.sh");
            },
            new_sh, nullptr)) {
        ::chmod(new_sh.c_str(), 0755);
        std::rename(new_sh.c_str(), dst_sh.c_str());
    }

    std::remove(zip_tmp.c_str());
    log_info("WeReadApi", "OTA update installed successfully: " + info.tag_name);
    return true;
}

bool WeReadApi::fetch_reading_stats(const std::string& mode, ReadingStats& out, std::string* err,
                                    const std::string& api_key_override) {
    out = ReadingStats{};
    out.mode = mode.empty() ? "overall" : mode;
    const std::string& key = api_key_override.empty() ? cfg_.weread_api_key : api_key_override;
    if (key.empty()) {
        if (err) *err = "未配置微信读书 API Key";
        return false;
    }

    Json body = Json::object();
    body["api_name"] = "/readdata/detail";
    body["mode"] = out.mode;
    body["baseTime"] = 0;
    body["skill_version"] = "1.0.7";

    std::map<std::string, std::string> hdrs = {
        {"Authorization", "Bearer " + key}
    };
    auto r = http_.post_json("https://i.weread.qq.com/api/agent/gateway", body.dump(), hdrs);
    if (!r.ok()) {
        if (r.status_code == 401 || r.status_code == 403) {
            if (err) *err = "API Key 无效或已失效，请检查";
        } else {
            if (err) *err = "请求官方阅读数据失败 (" +
                            (r.error.empty() ? std::to_string(r.status_code) : r.error) + ")";
        }
        return false;
    }

    Json root;
    if (!Json::parse(r.body, root) || !root.is_object()) {
        if (err) *err = "官方统计数据解析失败";
        return false;
    }

    int errcode = root["errcode"].as_int(root["errCode"].as_int(0));
    if (errcode != 0) {
        std::string emsg = root["errmsg"].as_string(root["errMsg"].as_string());
        if (err) *err = emsg.empty() ? ("官方接口返回错误 (" + std::to_string(errcode) + ")") : emsg;
        return false;
    }

    const Json* data = &root;
    if (root["data"].is_object()) data = &root["data"];
    else if (root["result"].is_object()) data = &root["result"];

    out.total_read_sec = (*data)["totalReadTime"].as_int64(0);
    out.read_days = (*data)["readDays"].as_int(0);
    out.day_avg_sec = (*data)["dayAverageReadTime"].as_int64(0);
    out.from_official_api = true;

    const Json& longest = (*data)["readLongest"];
    if (longest.is_array()) {
        for (const auto& entry : longest.as_array()) {
            if (!entry.is_object()) continue;
            const Json& bk = entry["book"].is_object() ? entry["book"] : entry;
            BookItem item;
            item.book_id = bk["bookId"].as_string(entry["bookId"].as_string());
            item.title = bk["title"].as_string(entry["title"].as_string());
            item.author = bk["author"].as_string(entry["author"].as_string());
            item.cover_url = bk["cover"].as_string(entry["cover"].as_string());
            item.format = bk["format"].as_string("epub");
            item.reading_time_sec = entry["readTime"].as_int64(entry["readingTime"].as_int64(0));
            if (!item.title.empty() && item.reading_time_sec > 0) {
                out.top_books.push_back(std::move(item));
            }
            if (out.top_books.size() >= 10) break;
        }
    }

    const Json& cats = (*data)["preferCategory"];
    if (cats.is_array()) {
        for (const auto& entry : cats.as_array()) {
            if (!entry.is_object()) continue;
            CategoryStat cs;
            cs.title = entry["categoryTitle"].as_string(entry["parentCategoryTitle"].as_string());
            cs.reading_time_sec = entry["readingTime"].as_int64(entry["readTime"].as_int64(0));
            cs.reading_count = entry["readingCount"].as_int(entry["bookCount"].as_int(0));
            cs.weight = entry["val"].as_double(0.0);
            if (!cs.title.empty() && (cs.reading_time_sec > 0 || cs.weight > 0.0)) {
                out.categories.push_back(std::move(cs));
            }
            if (out.categories.size() >= 8) break;
        }
        std::sort(out.categories.begin(), out.categories.end(), [](const CategoryStat& a, const CategoryStat& b) {
            if (a.reading_time_sec != b.reading_time_sec) return a.reading_time_sec > b.reading_time_sec;
            return a.weight > b.weight;
        });
    }

    log_info("WeReadApi", "Fetched official reading stats mode=" + out.mode +
             " total=" + std::to_string(out.total_read_sec) + "s days=" + std::to_string(out.read_days) +
             " top=" + std::to_string(out.top_books.size()) + " cats=" + std::to_string(out.categories.size()));
    return true;
}

int64_t WeReadApi::get_cache_size_bytes() const {
    return calc_dir_bytes(cfg_.cache_dir());
}

} // namespace wr
