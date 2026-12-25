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

    ime_pinyin::im_reset_search();
    size_t cnt = ime_pinyin::im_search(pinyin.c_str(), pinyin.size());
    if (cnt == 0) return;

    // Build syllable-segmented string (e.g., "fan'cui'ruo")
    const unsigned short* spl_pos = nullptr;
    size_t spl_num = ime_pinyin::im_get_spl_start_pos(spl_pos);
    if (spl_pos && spl_num > 0) {
        std::string seg;
        for (size_t i = 0; i < spl_num; ++i) {
            size_t b = spl_pos[i];
            size_t e = spl_pos[i + 1];
            if (b < pinyin.size() && e > b && e <= pinyin.size()) {
                if (!seg.empty()) seg.push_back('\'');
                seg += pinyin.substr(b, e - b);
            }
        }
        if (!seg.empty()) out_segmented = seg;
    }

    size_t limit = std::min<size_t>(cnt, static_cast<size_t>(max_candidates));
    ime_pinyin::char16 buf[64];
    for (size_t i = 0; i < limit; ++i) {
        if (ime_pinyin::im_get_candidate(i, buf, 63)) {
            std::string cand = utf16_to_utf8(buf, 63);
            if (!cand.empty()) out_candidates.push_back(std::move(cand));
        }
    }
}

} // namespace wr
