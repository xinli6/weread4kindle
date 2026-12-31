#include "core/config.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace wr {

namespace {
void ensure_dir(const std::string& path) {
    mkdir(path.c_str(), 0755);
}
} // namespace

bool AppConfig::load() {
    if (const char* env = std::getenv("WEREAD_DATA_DIR")) {
        if (*env) data_dir = env;
    }
    ensure_dir(data_dir);
    ensure_dir(cache_dir());

    std::ifstream ifs(config_file());
    if (!ifs.is_open()) {
        save();
        return false;
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    std::string err;
    if (!Json::parse(ss.str(), j, &err) || !j.is_object()) {
        log_warn("Config", "Failed to parse config.json: " + err);
        return false;
    }
    if (j["font_path"].is_string()) font_path = j["font_path"].as_string();
    if (j["font_size"].is_number()) font_size = j["font_size"].as_int(font_size);
    if (j["line_spacing"].is_number()) line_spacing = static_cast<float>(j["line_spacing"].as_double(line_spacing));
    if (j["margin_x"].is_number()) margin_x = j["margin_x"].as_int(margin_x);
    if (j["margin_top"].is_number()) margin_top = j["margin_top"].as_int(margin_top);
    if (j["margin_bottom"].is_number()) margin_bottom = j["margin_bottom"].as_int(margin_bottom);
    if (j["full_refresh_every"].is_number()) full_refresh_every = j["full_refresh_every"].as_int(full_refresh_every);
    if (j["dark_mode"].is_bool()) dark_mode = j["dark_mode"].as_bool(dark_mode);
    if (j["bg_gray"].is_number()) bg_gray = j["bg_gray"].as_int(bg_gray);
    if (j["bg_image"].is_string()) bg_image = j["bg_image"].as_string();
    if (j["sync_interval_sec"].is_number()) sync_interval_sec = j["sync_interval_sec"].as_int(sync_interval_sec);
    if (j["idle_timeout_sec"].is_number()) idle_timeout_sec = j["idle_timeout_sec"].as_int(idle_timeout_sec);
    if (j["last_book_id"].is_string()) last_book_id = j["last_book_id"].as_string();
    if (j["cookie_override"].is_string()) cookie_override = j["cookie_override"].as_string();
    if (j["github_token"].is_string()) github_token = j["github_token"].as_string();
    if (j["update_mirror"].is_string()) update_mirror = j["update_mirror"].as_string();
    if (j["weread_api_key"].is_string()) weread_api_key = j["weread_api_key"].as_string();
    return true;
}

bool AppConfig::save() const {
    ensure_dir(data_dir);
    ensure_dir(cache_dir());
    Json j = Json::object();
    j["font_path"] = font_path;
    j["font_size"] = font_size;
    j["line_spacing"] = static_cast<double>(line_spacing);
    j["margin_x"] = margin_x;
    j["margin_top"] = margin_top;
    j["margin_bottom"] = margin_bottom;
    j["full_refresh_every"] = full_refresh_every;
    j["dark_mode"] = dark_mode;
    j["bg_gray"] = bg_gray;
    if (!bg_image.empty()) j["bg_image"] = bg_image;
    j["sync_interval_sec"] = sync_interval_sec;
    j["idle_timeout_sec"] = idle_timeout_sec;
    j["last_book_id"] = last_book_id;
    j["cookie_override"] = cookie_override;
    if (!github_token.empty()) j["github_token"] = github_token;
    if (!update_mirror.empty()) j["update_mirror"] = update_mirror;
    if (!weread_api_key.empty()) j["weread_api_key"] = weread_api_key;

    std::ofstream ofs(config_file());
    if (!ofs.is_open()) return false;
    ofs << j.dump(2) << "\n";
    return true;
}

} // namespace wr
