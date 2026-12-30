#pragma once
#include "core/config.hpp"
#include "weread/http_client.hpp"
#include <cstdint>
#include <string>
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

// Lightweight StarDict (.ifo/.idx/.dict/.dict.dz) + online fallback dictionary service.
// Uses on-disk binary search on .idx so even 80MB+ dictionaries consume < 16KB RAM
// and resolve words in < 5ms on Kindle Voyage.
class DictService {
public:
    DictService(HttpClient& http, const AppConfig& cfg);

    // Scan local dictionary directories (weread4kindle/dict + koreader/data/dict).
    void reload_local_dicts();

    int local_dict_count() const { return static_cast<int>(dicts_.size()); }
    std::vector<std::string> local_dict_names() const;

    // Built-in free open-source StarDict catalog with live install status.
    std::vector<DictCatalogItem> list_catalog() const;

    // Download & extract a catalog StarDict (.zip) into <data_dir>/dict/<dir_name>/
    // using low-RAM streaming inflate, then reload local dictionaries.
    bool download_catalog_dict(const DictCatalogItem& item,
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

    void scan_dir(const std::string& dir_path, int depth = 0);
    bool load_ifo(const std::string& ifo_path);
    bool query_stardict(const StarDictInfo& d, const std::string& word, std::string& out_def) const;
    bool read_dict_slice(const StarDictInfo& d, uint64_t offset, uint32_t length, std::string& out_raw) const;
    bool lookup_online(const std::string& query, std::vector<DictEntryResult>& out);

    HttpClient& http_;
    const AppConfig& cfg_;
    std::vector<StarDictInfo> dicts_;
    bool scanned_ = false;
};

} // namespace wr
