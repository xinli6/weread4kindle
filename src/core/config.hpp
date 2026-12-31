#pragma once
#include <string>

namespace wr {

constexpr const char* kAppVersion = "v2.7.4";

struct AppConfig {
    std::string data_dir = "./data";
    std::string font_path;               // Empty = auto-detect Kindle/system CJK font
    int font_size = 42;                  // px at 300PPI (bold, comfortable Kindle reading size)
    float line_spacing = 1.55f;
    int margin_x = 58;
    int margin_top = 64;
    int margin_bottom = 68;
    int full_refresh_every = 8;          // Full GC16 refresh every N page turns to clear ghosting
    bool dark_mode = false;              // Night / Dark reading mode (white text on pure black)
    int bg_gray = 255;                   // Reading background gray level (255=white, 242/230/216=tinted paper)
    std::string bg_image;                // Optional reading background image path (empty = solid bg_gray)
    int sync_interval_sec = 60;          // Periodic reading time/progress heartbeat
    int idle_timeout_sec = 180;          // Stop counting reading time after 3 min no page turn
    std::string last_book_id;
    std::string cookie_override;         // Optional manual browser cookie fallback
    std::string github_token;            // Optional read-only GitHub PAT for private repo OTA updates
    std::string update_mirror;           // Optional GitHub download mirror prefix (empty = direct)
    std::string weread_api_key;          // Optional WeRead Agent Gateway API Key (wrk-...) for official reading stats

    std::string config_file() const { return data_dir + "/config.json"; }
    std::string cookies_file() const { return data_dir + "/cookies.json"; }
    std::string cache_dir() const { return data_dir + "/cache"; }
    std::string sync_queue_file() const { return data_dir + "/sync_queue.json"; }

    bool load();
    bool save() const;
};

} // namespace wr
