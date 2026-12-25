#pragma once
#include <string>
#include <vector>

namespace wr {

// Wrapper around AOSP Google Pinyin (libgooglepinyin) C++ decoder.
// Supports full-sentence pinyin, initial-letter abbreviations (e.g. "fcr" -> "反脆弱"),
// and automatic syllable segmentation.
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
               int max_candidates = 30);

private:
    bool ready_ = false;
};

} // namespace wr
