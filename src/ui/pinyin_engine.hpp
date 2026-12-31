#pragma once
#include <string>
#include <unordered_map>
#include <vector>

namespace wr {

// Wrapper around AOSP Google Pinyin (libgooglepinyin) C++ decoder.
// Features:
// - Full-sentence pinyin, initial-letter abbreviations ("fcr" -> "反脆弱"), syllable segmentation
// - Persistent per-pinyin user word frequency memory (user_pinyin_freq.json)
// - Native AOSP next-word prediction (im_get_predicts)
// - Partial multi-syllable prefix consumption (select prefix word, keep remaining pinyin)
// - Fast fuzzy pinyin with incremental search cache
class PinyinEngine {
public:
    PinyinEngine() = default;
    ~PinyinEngine();

    bool init(const std::string& data_dir);
    void shutdown();
    bool ready() const { return ready_; }

    // Query candidates for a raw lowercase ASCII pinyin string (e.g. "fancuiruo" or "fcr").
    void query(const std::string& pinyin,
               std::string& out_segmented,
               std::vector<std::string>& out_candidates,
               int max_candidates = 48);

    // Next-word association/prediction after committing a Chinese word (via AOSP im_get_predicts).
    void predict(const std::string& preceding_utf8,
                 std::vector<std::string>& out_predicts,
                 int max_predicts = 24);

    // Record user's chosen candidate so it floats to the top next time the same pinyin is typed.
    void record_selection(const std::string& pinyin, const std::string& word);

    // If user selected a prefix word (fewer characters than current pinyin syllables),
    // return the unconsumed trailing pinyin so long-sentence input continues seamlessly.
    std::string consume_prefix_pinyin(const std::string& pinyin, const std::string& chosen_word);

private:
    void load_user_freq();
    void save_user_freq() const;

    bool ready_ = false;
    std::string data_dir_;
    std::string last_exact_py_;
    std::unordered_map<std::string, std::unordered_map<std::string, int>> user_freq_;
    bool freq_dirty_ = false;
};

} // namespace wr
