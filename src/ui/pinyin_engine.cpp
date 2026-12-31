#include "ui/pinyin_engine.hpp"
#include "core/json.hpp"
#include "core/log.hpp"
#include "pinyinime.h"
#include <algorithm>
#include <fstream>
#include <sstream>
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

std::vector<ime_pinyin::char16> utf8_to_utf16(const std::string& s) {
    std::vector<ime_pinyin::char16> out;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0;
        if (c < 0x80) {
            cp = c; ++i;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            i += 4;
            continue; // BMP only for char16
        } else {
            ++i;
            continue;
        }
        if (cp <= 0xFFFF) out.push_back(static_cast<ime_pinyin::char16>(cp));
    }
    return out;
}

int count_utf8_chars(const std::string& s) {
    int n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++n;
    }
    return n;
}

} // namespace

PinyinEngine::~PinyinEngine() {
    shutdown();
}

bool PinyinEngine::init(const std::string& data_dir) {
    if (ready_) return true;
    data_dir_ = data_dir;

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
            load_user_freq();
            log_info("PinyinEngine", "Loaded Google Pinyin dict: " + dict_path);
            return true;
        }
    }
    log_warn("PinyinEngine", "dict_pinyin.dat not found; Pinyin IME disabled");
    return false;
}

void PinyinEngine::shutdown() {
    if (freq_dirty_) {
        save_user_freq();
        freq_dirty_ = false;
    }
    if (ready_) {
        ime_pinyin::im_flush_cache();
        ime_pinyin::im_close_decoder();
        ready_ = false;
        last_exact_py_.clear();
    }
}

void PinyinEngine::load_user_freq() {
    user_freq_.clear();
    if (data_dir_.empty()) return;
    std::ifstream ifs(data_dir_ + "/user_pinyin_freq.json");
    if (!ifs.is_open()) return;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_object()) return;
    for (const auto& kv : j.as_object()) {
        if (!kv.second.is_object()) continue;
        auto& wmap = user_freq_[kv.first];
        for (const auto& wkv : kv.second.as_object()) {
            int cnt = wkv.second.as_int(0);
            if (cnt > 0) wmap[wkv.first] = cnt;
        }
    }
}

void PinyinEngine::save_user_freq() const {
    if (data_dir_.empty()) return;
    Json root = Json::object();
    // Cap stored pinyin keys at 600 to keep startup & save < 5ms on Kindle flash
    int saved_keys = 0;
    for (const auto& kv : user_freq_) {
        if (saved_keys >= 600) break;
        Json obj = Json::object();
        for (const auto& wkv : kv.second) {
            if (wkv.second > 0) obj[wkv.first] = wkv.second;
        }
        root[kv.first] = std::move(obj);
        ++saved_keys;
    }
    std::ofstream ofs(data_dir_ + "/user_pinyin_freq.json");
    if (ofs.is_open()) ofs << root.dump();
}

void PinyinEngine::record_selection(const std::string& pinyin, const std::string& word) {
    if (pinyin.empty() || word.empty()) return;
    auto& wmap = user_freq_[pinyin];
    wmap[word] += 1;
    // Keep top 8 words per pinyin key
    if (wmap.size() > 8) {
        auto min_it = wmap.begin();
        for (auto it = wmap.begin(); it != wmap.end(); ++it) {
            if (it->second < min_it->second) min_it = it;
        }
        wmap.erase(min_it);
    }
    freq_dirty_ = true;
    save_user_freq();
}

std::string PinyinEngine::consume_prefix_pinyin(const std::string& pinyin, const std::string& chosen_word) {
    if (!ready_ || pinyin.empty() || chosen_word.empty()) return {};
    int chosen_chars = count_utf8_chars(chosen_word);
    if (chosen_chars <= 0) return {};

    // Ensure decoder holds exact search for `pinyin` so syllable boundaries are accurate
    if (last_exact_py_ != pinyin) {
        ime_pinyin::im_reset_search();
        ime_pinyin::im_search(pinyin.c_str(), pinyin.size());
        last_exact_py_ = pinyin;
    }

    const unsigned short* spl_pos = nullptr;
    size_t spl_num = ime_pinyin::im_get_spl_start_pos(spl_pos);
    if (!spl_pos || spl_num == 0) return {};

    // If user chose fewer characters than total syllables (e.g. chose "经济" from "jing'ji'xue"),
    // return the remaining unconsumed pinyin ("xue") so long-sentence input continues cleanly!
    if (static_cast<size_t>(chosen_chars) < spl_num) {
        size_t cut = spl_pos[chosen_chars];
        if (cut > 0 && cut < pinyin.size()) {
            return pinyin.substr(cut);
        }
    }
    return {};
}

void PinyinEngine::predict(const std::string& preceding_utf8,
                           std::vector<std::string>& out_predicts,
                           int max_predicts) {
    out_predicts.clear();
    if (!ready_ || preceding_utf8.empty()) return;

    auto u16 = utf8_to_utf16(preceding_utf8);
    if (u16.empty()) return;

    // AOSP im_get_predicts works best on the trailing 2-character (or 1-character) Chinese history
    auto try_predict_len = [&](size_t tail_len) {
        if (u16.size() < tail_len) return;
        std::vector<ime_pinyin::char16> hist(u16.end() - tail_len, u16.end());
        hist.push_back(0);
        ime_pinyin::char16 (*pre_buf)[ime_pinyin::kMaxPredictSize + 1] = nullptr;
        size_t cnt = ime_pinyin::im_get_predicts(hist.data(), pre_buf);
        if (!pre_buf || cnt == 0) return;
        for (size_t i = 0; i < cnt && static_cast<int>(out_predicts.size()) < max_predicts; ++i) {
            std::string cand = utf16_to_utf8(pre_buf[i], ime_pinyin::kMaxPredictSize);
            if (cand.empty()) continue;
            bool dup = false;
            for (const auto& ex : out_predicts) {
                if (ex == cand) { dup = true; break; }
            }
            if (!dup) out_predicts.push_back(std::move(cand));
        }
    };

    if (u16.size() >= 2) try_predict_len(2);
    if (static_cast<int>(out_predicts.size()) < max_predicts) try_predict_len(1);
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

    // 0. User frequency memory first! Previously selected words for this pinyin float to #1.
    auto fit = user_freq_.find(pinyin);
    if (fit != user_freq_.end() && !fit->second.empty()) {
        std::vector<std::pair<std::string, int>> ranked(fit->second.begin(), fit->second.end());
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
        });
        for (const auto& kv : ranked) append_unique(kv.first);
    }

    auto run_search = [&](const std::string& py, int take_limit, bool capture_seg, bool is_exact) -> size_t {
        // Leverage AOSP incremental prefix cache whenever extending the previous exact pinyin!
        bool can_incremental = is_exact && !last_exact_py_.empty() &&
                               py.size() > last_exact_py_.size() &&
                               py.compare(0, last_exact_py_.size(), last_exact_py_) == 0;
        if (!can_incremental) {
            ime_pinyin::im_reset_search();
        }
        size_t cnt = ime_pinyin::im_search(py.c_str(), py.size());
        last_exact_py_ = is_exact ? py : std::string();
        if (cnt == 0) return 0;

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
        return cnt;
    };

    // 1. Exact pinyin search first (fast incremental path!)
    size_t exact_cnt = run_search(pinyin, max_candidates, true, true);

    // 2. Smart fuzzy pinyin: only run fuzzy variants when exact search has few results (< 10)
    //    or for short/medium queries (<= 10 chars) where fuzzy typos are common, keeping typing snappy!
    if (exact_cnt < 10 && pinyin.size() <= 10 && static_cast<int>(out_candidates.size()) < max_candidates) {
        std::vector<std::string> variants;
        auto add_variant = [&](const std::string& v) {
            if (v.empty() || v == pinyin || variants.size() >= 4) return;
            for (const auto& x : variants) {
                if (x == v) return;
            }
            variants.push_back(v);
        };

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

        // Internal syllable fuzzy swap using segmented syllables (e.g. shen'zen -> shen'zhen)
        if (out_segmented.find('\'') != std::string::npos) {
            size_t q = out_segmented.find('\'');
            std::string tail = out_segmented.substr(q + 1);
            std::string head = out_segmented.substr(0, q);
            if (tail.size() >= 2 && (tail.compare(0, 2, "zh") == 0 ||
                                     tail.compare(0, 2, "ch") == 0 ||
                                     tail.compare(0, 2, "sh") == 0)) {
                add_variant(head + tail[0] + tail.substr(2));
            } else if (!tail.empty() && (tail[0] == 'z' || tail[0] == 'c' || tail[0] == 's')) {
                add_variant(head + tail[0] + "h" + tail.substr(1));
            }
        }

        for (const auto& v : variants) {
            if (static_cast<int>(out_candidates.size()) >= max_candidates) break;
            run_search(v, 6, out_candidates.empty(), false);
        }
    }
}

} // namespace wr
