#pragma once
#include "core/config.hpp"
#include "weread/http_client.hpp"
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace wr {

struct DictEntryResult {
    std::string dict_name;
    std::string headword;
    std::string definition;
    bool from_online = false;
};

struct DictCatalogItem {
    std::string id;
    std::string name;
    std::string desc;
    std::string url;
    std::string dir_name;
    int64_t approx_bytes = 0;
    bool installed = false;
};

struct LocalDictItem {
    std::string id;        // Stable unique path key (idx_path)
    std::string name;      // Display bookname
    int64_t total_bytes = 0;
    bool deletable = false;   // true when located under <data_dir>/dict/
    bool is_koreader = false; // true when shared from /mnt/us/koreader/data/dict/
};

struct DictDownloadProgress {
    bool active = false;
    std::string dict_id;
    std::string dict_name;
    int pct = 0;
    bool extracting = false;
    uint64_t revision = 0;
};

// Lightweight StarDict (.ifo/.idx/.dict/.dict.dz) + online fallback dictionary service.
// Uses on-disk binary search on .idx so even 80MB+ dictionaries consume < 16KB RAM
// and resolve words in < 5ms on Kindle Voyage.
class DictService {
public:
    DictService(HttpClient& http, const AppConfig& cfg);
    ~DictService();

    // Scan local dictionary directories (weread4kindle/dict + koreader/data/dict).
    void reload_local_dicts();

    int local_dict_count() const;
    std::vector<std::string> local_dict_names() const;
    std::vector<LocalDictItem> list_local_dicts() const;
    // Move a local dictionary up (delta = -1) or down (delta = +1) in lookup priority & persist order.
    bool move_local_dict(const std::string& dict_id, int delta);
    // Delete any local dictionary stored inside <data_dir>/dict/ (online-downloaded, Wi-Fi uploaded, or manual).
    bool remove_local_dict(const std::string& dict_id);

    // Built-in free open-source StarDict catalog with live install status.
    std::vector<DictCatalogItem> list_catalog() const;

    // Start non-blocking background download + streaming unzip of a catalog dictionary
    // (uses its own HttpClient so reading & page turns are never blocked!).
    bool start_background_download(const DictCatalogItem& item);
    void cancel_background_download();
    DictDownloadProgress download_progress() const;
    bool pop_download_notice(std::string& out_msg);

    // Synchronous download & extract (used by Wi-Fi URL import thread)
    bool download_catalog_dict(const DictCatalogItem& item,
                               const HttpClient::ProgressCb& progress_cb,
                               std::string* err = nullptr);

    // Install a StarDict .zip already saved on disk (used by Wi-Fi upload) into <data_dir>/dict/<dir_name>/
    bool install_zip_file(const std::string& zip_path,
                          const std::string& dir_name,
                          std::string* err = nullptr);

    // Stream-convert a g0v/moedict-data dict-revised JSON file on disk directly into
    // a standard StarDict dictionary (.ifo/.idx/.dict) with minimal RAM (< 8MB).
    bool install_moedict_json_file(const std::string& json_path,
                                   const std::string& dir_name,
                                   std::atomic<bool>* cancel_flag = nullptr,
                                   std::string* err = nullptr);

    // Download & install a StarDict .zip from an arbitrary direct HTTP(S) URL
    bool install_zip_url(const std::string& url,
                         const std::string& dir_name,
                         const HttpClient::ProgressCb& progress_cb,
                         std::string* err = nullptr);

    // Remove a previously downloaded catalog dictionary from <data_dir>/dict/<dir_name>/
    bool remove_catalog_dict(const std::string& dir_name);

    // Look up a word/phrase across all local StarDict dictionaries; if no local hit
    // (or include_online is true), falls back to lightweight online dictionary when connected.
    std::vector<DictEntryResult> lookup(const std::string& raw_query, bool force_online = false);

private:
    struct StarDictInfo {
        std::string bookname;
        std::string idx_path;
        std::string dict_path;
        bool is_dictzip = false;
        bool is_64bit_idx = false;
        char same_type_seq = 'm';
        int64_t idx_file_size = 0;
        int64_t dict_file_size = 0;
    };

    void scan_dir(const std::string& dir_path, int depth, std::vector<StarDictInfo>& out);
    bool load_ifo(const std::string& ifo_path, std::vector<StarDictInfo>& out);
    std::vector<std::string> load_dict_order() const;
    void save_dict_order(const std::vector<std::string>& order) const;
    bool query_stardict(const StarDictInfo& d, const std::string& word, std::string& out_def) const;
    bool read_dict_slice(const StarDictInfo& d, uint64_t offset, uint32_t length, std::string& out_raw) const;
    bool lookup_moedict(const std::string& query, std::vector<DictEntryResult>& out);
    bool lookup_online(const std::string& query, std::vector<DictEntryResult>& out);

    HttpClient& http_;
    const AppConfig& cfg_;
    mutable std::mutex dicts_mu_;
    std::vector<StarDictInfo> dicts_;
    bool scanned_ = false;

    mutable std::mutex dl_mu_;
    DictDownloadProgress dl_prog_;
    std::string dl_notice_;
    std::atomic<bool> dl_cancel_{false};
    std::thread dl_thread_;
};

} // namespace wr
