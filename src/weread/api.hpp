#pragma once
#include "core/config.hpp"
#include "weread/http_client.hpp"
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace wr {

struct BookItem {
    std::string book_id;
    std::string title;
    std::string author;
    std::string cover_url;
    std::string format;      // "epub" or "txt"
    int64_t version = 0;     // Book version (required by addBookmark / review/add)
    int progress_pct = 0;    // 0..100
    int chapter_uid = 0;
    int chapter_idx = 0;
    int chapter_offset = 0;
    int64_t reading_time_sec = 0;
    int64_t read_update_time = 0;
    bool is_top = false;         // Pinned to top of bookshelf (cloud isTop or local override)
    int64_t pinned_at = 0;       // Timestamp when pinned locally (0 if cloud-only or unpinned)
};

// Sort bookshelf items: pinned books first (by max(read_update_time, pinned_at) desc),
// followed by unpinned books (by read_update_time desc).
void sort_bookshelf(std::vector<BookItem>& books);

struct ChapterInfo {
    int chapter_uid = 0;
    int chapter_idx = 0;
    std::string title;
    int level = 1;
    int word_count = 0;
    std::string review_id;   // Non-empty for WeChat Official Account (MP_WXS_*) articles
};

struct BookProgress {
    std::string book_id;
    int chapter_uid = 0;
    int chapter_idx = 0;
    int chapter_offset = 0;
    int progress_pct = 0;
    int64_t reading_time_sec = 0;
    int64_t update_time = 0;
    std::string summary;
};

struct FontItem {
    std::string id;          // e.g. "cejk", "syst", or local filename
    std::string name;        // Display name e.g. "仓耳今楷 04"
    std::string suffix;      // "ttf" or "otf"
    std::string url;         // Official WeRead zip CDN URL (empty for local-only fonts)
    int64_t zip_size = 0;
    std::string local_path;  // Non-empty if already downloaded or found in /mnt/us/fonts
    bool is_official = false;
};

struct SearchBookResult {
    BookItem book;
    std::string intro;
    std::string category;
    std::string publisher;
    int rating_pct = 0;      // 0..100 (e.g. 92 -> 92% 推荐)
    bool on_shelf = false;
};

struct BookDetailInfo {
    BookItem book;
    std::string intro;
    std::string category;
    std::string publisher;
    std::string publish_time;
    int word_count = 0;
    int rating_pct = 0;      // 0..100 (from newRating / 10)
    int rating_count = 0;
};

struct BookSearchHit {
    int chapter_uid = 0;
    std::string chapter_title;
    std::string snippet;
    int char_offset = 0;
    std::string keyword;
};

struct PageBookmarkItem {
    std::string bookmark_id; // WeRead cloud bookmarkId (empty if created offline before sync)
    int chapter_uid = 0;
    int char_offset = 0;
    std::string chapter_title;
    std::string snippet;
    int64_t created_at = 0;
};

struct ReviewCommentItem {
    std::string author_name;
    std::string reply_to_name;
    std::string content;
    int64_t create_time = 0;
};

struct BookNoteItem {
    std::string bookmark_id; // WeRead bookmarkId / reviewId (for deletion/sync/comments)
    int chapter_uid = 0;
    std::string chapter_title;
    std::string mark_text;   // Highlighted passage from the book
    std::string thought;     // User's personal note/comment (empty for pure highlight)
    int range_start = -1;    // Character offset within chapter (from WeRead "range", -1 if unknown)
    int64_t create_time = 0;
    int likes_count = 0;     // Number of likes on this thought
    int comments_count = 0;  // Number of comments on this thought
};

struct UserProfile {
    std::string user_vid;
    std::string name;
    std::string avatar_url;
    std::string location;
    std::string medal_title;
    bool is_paying_member = false;
    bool is_trial_member = false;
    int member_remain_days = 0;
    std::string member_label; // e.g. "付费会员 · 剩30天", "体验卡 · 剩7天", "非会员"
};

struct UpdateInfo {
    std::string tag_name;
    std::string title;
    std::string download_url;
    std::string asset_api_url;
    std::string asset_name;
    int64_t size_bytes = 0;
    bool has_update = false;
};

struct CategoryStat {
    std::string title;          // categoryTitle (or parentCategoryTitle)
    int64_t reading_time_sec = 0;
    int reading_count = 0;      // number of books read in this category
    double weight = 0.0;        // val (normalized preference score)
};

struct ReadingStats {
    std::string mode;                // "overall", "annually", "monthly", "weekly"
    int64_t total_read_sec = 0;      // totalReadTime (seconds)
    int read_days = 0;               // readDays (valid reading days)
    int64_t day_avg_sec = 0;         // dayAverageReadTime (seconds)
    std::vector<BookItem> top_books; // readLongest (up to 10 books, sorted descending)
    std::vector<CategoryStat> categories; // preferCategory (up to 8 categories)
    bool from_official_api = false;
};

class WeReadApi {
public:
    WeReadApi(HttpClient& http, const AppConfig& cfg);

    bool fetch_bookshelf(std::vector<BookItem>& out, std::string* err = nullptr, bool prefer_cache = false);
    void touch_book_read_time(const std::string& book_id, int64_t ts = 0) const;
    bool set_book_pinned(const std::string& book_id, bool pinned, int64_t ts = 0) const;
    bool fetch_chapters(const std::string& book_id, std::vector<ChapterInfo>& out, std::string* err = nullptr);
    bool fetch_chapter_content(const std::string& book_id, int chapter_uid, const std::string& format,
                               std::string& out_html, std::string* err = nullptr,
                               bool force_refresh = false, const std::string& review_id = "");
    bool fetch_book_progress(const std::string& book_id, BookProgress& out, std::string* err = nullptr);
    bool fetch_book_info(const std::string& book_id, BookDetailInfo& out, std::string* err = nullptr);

    // Download & cache an illustration image locally; returns local file path on success.
    bool fetch_image(const std::string& book_id, const std::string& image_url, std::string& out_local_path);
    // Fast non-blocking check for locally cached illustration image (returns empty string if not on disk).
    std::string cached_image_path(const std::string& book_id, const std::string& image_url) const;
    // Download & cache a book cover locally (hd=true fetches highest-res t9_/t8_/t7_ variant for lock screen).
    bool fetch_cover(const std::string& book_id, const std::string& cover_url, std::string& out_local_path,
                     bool hd = false);
    // Fast non-blocking check for locally cached cover (returns empty string if not on disk).
    std::string cached_cover_path(const std::string& book_id, bool hd = false) const;
    // Fetch & cache the latest article title for a WeChat Official Account (MP_WXS_*).
    std::string fetch_mp_latest_title(const std::string& book_id, int64_t book_version = 0,
                                      bool allow_network = true);

    bool is_chapter_cached(const std::string& book_id, int chapter_uid, const std::string& review_id = "") const;
    int count_cached_chapters(const std::string& book_id, const std::vector<ChapterInfo>& chapters) const;
    // Fast check whether a book has been fully downloaded for offline reading.
    bool is_book_offline(const std::string& book_id) const;

    // Download all chapters & illustrations for offline reading.
    // Callback returns false to cancel. Returns number of chapters now cached.
    using DownloadProgressCb = std::function<bool(int done, int total, const std::string& cur_title)>;
    int download_full_book(const BookItem& book, const std::vector<ChapterInfo>& chapters,
                           const DownloadProgressCb& cb = nullptr, bool force_refresh = false);

    // List all available fonts (local /mnt/us/fonts + downloaded + 28 official WeRead fonts)
    std::vector<FontItem> list_fonts();

    // Download and unzip an official WeRead font zip into <data_dir>/fonts/
    bool download_official_font(FontItem& font,
                                const HttpClient::ProgressCb& progress_cb = nullptr,
                                std::string* err = nullptr);

    // Search WeRead bookstore, in-book full-text search, real hot search terms, and add books to shelf
    bool fetch_hot_search(std::vector<std::string>& out, std::string* err = nullptr);
    bool search_books(const std::string& keyword, std::vector<SearchBookResult>& out, std::string* err = nullptr);
    bool search_in_book(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                        const std::string& keyword, std::vector<BookSearchHit>& out,
                        std::string* err = nullptr);
    bool fetch_book_notes(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                          std::vector<BookNoteItem>& out, std::string* err = nullptr);
    void save_book_notes(const std::string& book_id, const std::vector<BookNoteItem>& notes) const;
    bool fetch_review_comments(const std::string& review_id,
                               int& out_likes_count,
                               int& out_comments_count,
                               std::vector<ReviewCommentItem>& out_comments,
                               std::string* err = nullptr);
    bool fetch_page_bookmarks(const std::string& book_id, const std::vector<ChapterInfo>& chapters,
                              std::vector<PageBookmarkItem>& out, std::string* err = nullptr);
    bool add_page_bookmark(const std::string& book_id, int chapter_uid, int chapter_idx, int64_t book_version,
                           int char_offset, const std::string& snippet,
                           std::string& out_bookmark_id, std::string* err = nullptr);
    bool add_bookmark(const std::string& book_id, int chapter_uid, int chapter_idx, int64_t book_version,
                      int start_offset, int end_offset, const std::string& mark_text,
                      std::string& out_bookmark_id, std::string* err = nullptr);
    bool add_review(const std::string& book_id, int chapter_uid, int64_t book_version,
                    int start_offset, int end_offset, const std::string& abstract_text,
                    const std::string& thought_text, std::string& out_review_id,
                    std::string* err = nullptr);
    bool remove_bookmark(const std::string& bookmark_id, std::string* err = nullptr);
    bool remove_review(const std::string& review_id, std::string* err = nullptr);
    bool add_to_shelf(const std::string& book_id, std::string* err = nullptr);

    // Fetch current user's profile (nickname, avatar, location, medal) & cache avatar locally
    bool fetch_user_profile(UserProfile& out, std::string* err = nullptr, bool prefer_cache = false);
    bool fetch_avatar(const std::string& user_vid, const std::string& avatar_url, std::string& out_local_path);

    // Official WeRead Agent Gateway /readdata/detail (requires cfg_.weread_api_key or explicit override)
    bool fetch_reading_stats(const std::string& mode, ReadingStats& out, std::string* err = nullptr,
                             const std::string& api_key_override = "");

    // OTA wireless self-update via GitHub Releases (supports both public & private repos via config.json github_token)
    bool check_app_update(const std::string& current_version, UpdateInfo& out, std::string* err = nullptr);
    bool install_app_update(const UpdateInfo& info,
                            const HttpClient::ProgressCb& progress_cb = nullptr,
                            std::string* err = nullptr);

    // Cache management
    void clear_runtime_cache();
    int clear_book_cache(const std::string& book_id);
    int clear_all_book_cache();
    int64_t get_cache_size_bytes() const;

private:
    std::string chapter_cache_path(const std::string& book_id, int chapter_uid, const std::string& review_id = "") const;
    bool fetch_mp_articles(const std::string& book_id, std::vector<ChapterInfo>& out, std::string* err);
    bool fetch_mp_article_content(const std::string& book_id, const std::string& review_id,
                                  std::string& out_html, std::string* err, bool force_refresh);
    std::string chapters_meta_path(const std::string& book_id) const;
    std::string image_cache_path(const std::string& book_id, const std::string& url) const;
    std::string ensure_psvts(const std::string& book_id);
    bool try_renew_session();

    HttpClient& http_;
    const AppConfig& cfg_;
    std::mutex psvts_mu_;
    std::map<std::string, std::string> psvts_cache_;
};

} // namespace wr
