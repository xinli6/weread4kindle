#include "ui/pinyin_engine.hpp"
#include "core/log.hpp"
#include "pinyinime.h"
#include <algorithm>
#include <sys/stat.h>

namespace wr {

namespace {

bool file_exists_nonempty(const std::string& p) {
    struct stat st{};
    return !p.empty() && ::stat(p.c_str(), &st) == 0 && st.st_size > 0;
}

std::string utf16_to_utf8(const ime_pinyin::char16* src, size_t max_len) {
    std::string out;
    for (size_t i = 0; i < max_len && src[i] != 0; ++i) {
        uint32_t cp = src[i];
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

} // namespace

PinyinEngine::~PinyinEngine() {
    shutdown();
}

bool PinyinEngine::init(const std::string& data_dir) {
    if (ready_) return true;

    std::vector<std::string> candidates = {
        data_dir + "/dict_pinyin.dat",
        "/mnt/us/extensions/weread4kindle/data/dict_pinyin.dat",
        "/mnt/us/weread4kindle/dict_pinyin.dat",
        "kual/weread4kindle/data/dict_pinyin.dat",
        "data/dict_pinyin.dat"
    };

    for (const auto& dict_path : candidates) {
        if (!file_exists_nonempty(dict_path)) continue;
        std::string user_dict = data_dir + "/user_pinyin.dat";
        if (ime_pinyin::im_open_decoder(dict_path.c_str(), user_dict.c_str())) {
            ime_pinyin::im_set_max_lens(32, 16);
            ready_ = true;
            log_info("PinyinEngine", "Loaded Google Pinyin dict: " + dict_path);
            return true;
        }
    }
    log_warn("PinyinEngine", "dict_pinyin.dat not found; Pinyin IME disabled");
    return false;
}

void PinyinEngine::shutdown() {
    if (ready_) {
        ime_pinyin::im_close_decoder();
        ready_ = false;
    }
}

void PinyinEngine::query(const std::string& pinyin,
                         std::string& out_segmented,
                         std::vector<std::string>& out_candidates,
                         int max_candidates) {
    out_segmented = pinyin;
    out_candidates.clear();
    if (!ready_ || pinyin.empty()) return;

    auto append_unique = [&](const std::string& cand) {
        if (cand.empty() || static_cast<int>(out_candidates.size()) >= max_candidates) return;
        for (const auto& existing : out_candidates) {
            if (existing == cand) return;
        }
        out_candidates.push_back(cand);
    };

    auto run_search = [&](const std::string& py, int take_limit, bool capture_seg) {
        ime_pinyin::im_reset_search();
        size_t cnt = ime_pinyin::im_search(py.c_str(), py.size());
        if (cnt == 0) return;

        if (capture_seg) {
            const unsigned short* spl_pos = nullptr;
            size_t spl_num = ime_pinyin::im_get_spl_start_pos(spl_pos);
            if (spl_pos && spl_num > 0) {
                std::string seg;
                for (size_t i = 0; i < spl_num; ++i) {
                    size_t b = spl_pos[i];
                    size_t e = spl_pos[i + 1];
                    if (b < py.size() && e > b && e <= py.size()) {
                        if (!seg.empty()) seg.push_back('\'');
                        seg += py.substr(b, e - b);
                    }
                }
                if (!seg.empty()) out_segmented = seg;
            }
        }

        size_t limit = std::min<size_t>(cnt, static_cast<size_t>(take_limit));
        ime_pinyin::char16 buf[64];
        for (size_t i = 0; i < limit && static_cast<int>(out_candidates.size()) < max_candidates; ++i) {
            if (ime_pinyin::im_get_candidate(i, buf, 63)) {
                append_unique(utf16_to_utf8(buf, 63));
            }
        }
    };

    // 1. Exact pinyin search first (keeps exact matches at the top)
    run_search(pinyin, std::max(12, max_candidates / 2), true);

    // 2. Fuzzy pinyin (模糊拼音): z/zh, c/ch, s/sh, n/l, f/h, r/l, an/ang, en/eng, in/ing
    std::vector<std::string> variants;
    auto add_variant = [&](const std::string& v) {
        if (v.empty() || v == pinyin || variants.size() >= 6) return;
        for (const auto& x : variants) {
            if (x == v) return;
        }
        variants.push_back(v);
    };

    // Initial fuzzy swaps at start of input
    auto try_prefix = [&](const char* from, const char* to) {
        size_t n = std::char_traits<char>::length(from);
        if (pinyin.size() >= n && pinyin.compare(0, n, from) == 0) {
            add_variant(std::string(to) + pinyin.substr(n));
        }
    };
    if (pinyin.size() >= 2 && (pinyin.compare(0, 2, "zh") == 0 ||
                               pinyin.compare(0, 2, "ch") == 0 ||
                               pinyin.compare(0, 2, "sh") == 0)) {
        add_variant(std::string(1, pinyin[0]) + pinyin.substr(2));
    } else if (!pinyin.empty() && (pinyin[0] == 'z' || pinyin[0] == 'c' || pinyin[0] == 's')) {
        add_variant(std::string(1, pinyin[0]) + "h" + pinyin.substr(1));
    }
    try_prefix("n", "l");
    try_prefix("l", "n");
    try_prefix("f", "h");
    try_prefix("h", "f");
    try_prefix("r", "l");

    // Final nasal fuzzy swaps (an<->ang, en<->eng, in<->ing) at end of input
    auto try_suffix = [&](const char* from, const char* to) {
        size_t n = std::char_traits<char>::length(from);
        if (pinyin.size() >= n + 1 && pinyin.compare(pinyin.size() - n, n, from) == 0) {
            add_variant(pinyin.substr(0, pinyin.size() - n) + to);
        }
    };
    try_suffix("ang", "an");
    try_suffix("eng", "en");
    try_suffix("ing", "in");
    if (pinyin.size() >= 3 && pinyin.back() == 'n') {
        try_suffix("an", "ang");
        try_suffix("en", "eng");
        try_suffix("in", "ing");
    }

    // Also try replacing internal z/zh, c/ch, s/sh, an/ang, en/eng, in/ing when segmented
    for (const auto& v : variants) {
        if (static_cast<int>(out_candidates.size()) >= max_candidates) break;
        run_search(v, 6, out_candidates.empty());
    }

    // Fill remaining slots from exact search if space remains
    if (static_cast<int>(out_candidates.size()) < max_candidates) {
        run_search(pinyin, max_candidates, false);
    }
}

} // namespace wr
