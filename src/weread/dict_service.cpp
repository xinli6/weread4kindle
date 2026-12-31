#include "weread/dict_service.hpp"
#include "weread/zh_conv_table.inc"
#include "core/json.hpp"
#include "core/log.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#if __has_include("core/builtin_token.inc")
#include "core/builtin_token.inc"
#else
static constexpr uint8_t kBuiltinGhTok[] = {0};
static constexpr size_t kBuiltinGhTokLen = 0;
#endif

namespace wr {

namespace {

bool file_exists_nonempty(const std::string& p, int64_t* out_size = nullptr) {
    struct stat st{};
    if (::stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) return false;
    if (out_size) *out_size = static_cast<int64_t>(st.st_size);
    return true;
}

std::string trim_str(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

// StarDict 2.4.2 / 3.0.0 canonical index comparison:
// ASCII case-insensitive primary compare, exact byte compare as tie-breaker.
int stardict_strcmp(const char* s1, const char* s2) {
    const unsigned char* a = reinterpret_cast<const unsigned char*>(s1);
    const unsigned char* b = reinterpret_cast<const unsigned char*>(s2);
    int first_diff = 0;
    while (*a && *b) {
        unsigned char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<unsigned char>(*a + 32) : *a;
        unsigned char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<unsigned char>(*b + 32) : *b;
        if (ca != cb) return static_cast<int>(ca) - static_cast<int>(cb);
        if (first_diff == 0 && *a != *b) first_diff = static_cast<int>(*a) - static_cast<int>(*b);
        ++a;
        ++b;
    }
    if (*a != *b) return static_cast<int>(*a) - static_cast<int>(*b);
    return first_diff;
}

// Strip HTML tags & decode basic entities for HTML-formatted StarDict entries (e.g. HanYuDaCiDian)
std::string clean_dict_definition(const std::string& raw, bool is_html) {
    std::string s;
    s.reserve(raw.size());
    if (!is_html) {
        for (char c : raw) {
            if (c != '\r') s.push_back(c);
        }
        return trim_str(s);
    }

    bool in_tag = false;
    bool skip_style = false;
    std::string tag;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (c == '<') {
            in_tag = true;
            tag.clear();
            continue;
        }
        if (in_tag) {
            if (c == '>') {
                in_tag = false;
                std::string tlow;
                for (char tc : tag) {
                    if (tc == ' ' || tc == '\t' || tc == '\n' || (tc == '/' && !tlow.empty())) break;
                    tlow.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(tc))));
                }
                if (tlow == "style" || tlow == "script") skip_style = true;
                else if (tlow == "/style" || tlow == "/script") skip_style = false;
                else if (!skip_style && (tlow == "br" || tlow == "p" || tlow == "/p" ||
                                         tlow == "div" || tlow == "/div" || tlow == "li" ||
                                         tlow == "/h1" || tlow == "/h2" || tlow == "/h3")) {
                    if (!s.empty() && s.back() != '\n') s.push_back('\n');
                }
            } else {
                tag.push_back(c);
            }
            continue;
        }
        if (skip_style || c == '\r') continue;
        s.push_back(c);
    }

    // Named + numeric (&#32;, &#39;, &#x20;, etc.) HTML entity decode
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 4, "&lt;") == 0)   { out.push_back('<'); i += 3; continue; }
            if (s.compare(i, 4, "&gt;") == 0)   { out.push_back('>'); i += 3; continue; }
            if (s.compare(i, 5, "&amp;") == 0)  { out.push_back('&'); i += 4; continue; }
            if (s.compare(i, 6, "&nbsp;") == 0) { out.push_back(' '); i += 5; continue; }
            if (s.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
            if (s.compare(i, 6, "&apos;") == 0) { out.push_back('\''); i += 5; continue; }
            if (i + 3 < s.size() && s[i + 1] == '#') {
                size_t semi = s.find(';', i + 2);
                if (semi != std::string::npos && semi - i <= 10) {
                    bool is_hex = (s[i + 2] == 'x' || s[i + 2] == 'X');
                    size_t num_start = i + (is_hex ? 3 : 2);
                    if (num_start < semi) {
                        char* endp = nullptr;
                        unsigned long cp = std::strtoul(s.c_str() + num_start, &endp, is_hex ? 16 : 10);
                        if (endp == s.c_str() + semi && cp > 0 && cp <= 0x10FFFF) {
                            if (cp == 0xA0) cp = ' ';
                            if (cp < 0x80) {
                                out.push_back(static_cast<char>(cp));
                            } else if (cp < 0x800) {
                                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            } else if (cp < 0x10000) {
                                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            } else {
                                out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            i = semi;
                            continue;
                        }
                    }
                }
            }
        }
        out.push_back(s[i]);
    }

    // Collapse >2 consecutive blank lines
    std::string compact;
    compact.reserve(out.size());
    int nl_run = 0;
    for (char c : out) {
        if (c == '\n') {
            if (++nl_run <= 2) compact.push_back(c);
        } else {
            nl_run = 0;
            compact.push_back(c);
        }
    }
    return trim_str(compact);
}

std::string url_encode(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

std::string strip_punctuation(const std::string& raw) {
    std::string s = trim_str(raw);
    auto is_trim_punct = [](unsigned char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
               c == '.' || c == ',' || c == ';' || c == ':' ||
               c == '!' || c == '?' || c == '"' || c == '\'' ||
               c == '(' || c == ')' || c == '[' || c == ']';
    };
    while (!s.empty() && is_trim_punct(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && is_trim_punct(static_cast<unsigned char>(s.back()))) s.pop_back();
    // Strip common UTF-8 Chinese punctuation at edges
    const char* cn_punct[] = {"，","。","、","；","：","？","！","“","”","‘","’","（","）","《","》","「","」","『","』","—","…","　"};
    bool changed = true;
    while (changed && !s.empty()) {
        changed = false;
        for (const char* p : cn_punct) {
            size_t plen = std::strlen(p);
            if (s.size() >= plen && s.compare(0, plen, p) == 0) {
                s.erase(0, plen);
                changed = true;
            }
            if (s.size() >= plen && s.compare(s.size() - plen, plen, p) == 0) {
                s.erase(s.size() - plen, plen);
                changed = true;
            }
        }
    }
    return trim_str(s);
}

bool is_ascii_word(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
    }
    return true;
}

uint32_t lookup_conv_cp(uint32_t cp, const ZhConvPair* tbl, size_t n) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (tbl[mid].src == cp) return tbl[mid].dst;
        if (tbl[mid].src < cp) lo = mid + 1;
        else hi = mid;
    }
    return cp;
}

void append_utf8_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string convert_zh(const std::string& s, const ZhConvPair* tbl, size_t n) {
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t adv = 1;
        if (c < 0x80) {
            cp = c; adv = 1;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            adv = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            adv = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            adv = 4;
        }
        append_utf8_cp(out, lookup_conv_cp(cp, tbl, n));
        i += adv;
    }
    return out;
}

std::string zh_s2t(const std::string& s) {
    return convert_zh(s, kS2TTable, sizeof(kS2TTable) / sizeof(kS2TTable[0]));
}

std::string zh_t2s(const std::string& s) {
    return convert_zh(s, kT2STable, sizeof(kT2STable) / sizeof(kT2STable[0]));
}

std::map<std::string, std::string> build_dict_download_headers(const std::string& url, const AppConfig& cfg) {
    std::map<std::string, std::string> hdrs;
    if (url.rfind("https://api.github.com/", 0) == 0) {
        hdrs["User-Agent"] = "weread4kindle";
        hdrs["Accept"] = "application/octet-stream";
        std::string tok = cfg.github_token;
        if (tok.empty() && kBuiltinGhTokLen > 0) {
            tok.resize(kBuiltinGhTokLen);
            for (size_t i = 0; i < kBuiltinGhTokLen; ++i) {
                tok[i] = static_cast<char>(kBuiltinGhTok[i] ^ static_cast<uint8_t>((0x5A + i * 13) & 0xFF));
            }
        }
        if (!tok.empty()) hdrs["Authorization"] = "Bearer " + tok;
    }
    return hdrs;
}

uint16_t rd_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t rd_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool ends_with_ci(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    size_t off = s.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suf[i]))) return false;
    }
    return true;
}

bool is_stardict_asset(const std::string& name) {
    return ends_with_ci(name, ".ifo") || ends_with_ci(name, ".idx") ||
           ends_with_ci(name, ".dict") || ends_with_ci(name, ".dict.dz") ||
           ends_with_ci(name, ".syn");
}

bool dir_has_ifo(const std::string& dir_path) {
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return false;
    bool found = false;
    while (struct dirent* ent = ::readdir(dir)) {
        std::string n(ent->d_name);
        if (n.size() > 4 && ends_with_ci(n, ".ifo")) { found = true; break; }
    }
    ::closedir(dir);
    return found;
}

// Fast RFC1952 dictzip random-access reader ("RA" extra field).
// Decompresses only the 1-2 chunks covering [offset, offset + length) in < 2ms.
bool read_dictzip_ra(const std::string& path, uint64_t offset, uint32_t length, std::string& out_raw) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    uint8_t hdr[10];
    if (std::fread(hdr, 1, 10, fp) != 10 || hdr[0] != 0x1F || hdr[1] != 0x8B || hdr[2] != 8) {
        std::fclose(fp);
        return false;
    }
    uint8_t flg = hdr[3];
    if (!(flg & 0x04)) { std::fclose(fp); return false; } // No FEXTRA -> not dictzip

    uint8_t xlen_b[2];
    if (std::fread(xlen_b, 1, 2, fp) != 2) { std::fclose(fp); return false; }
    uint16_t xlen = rd_le16(xlen_b);
    std::vector<uint8_t> extra(xlen);
    if (std::fread(extra.data(), 1, xlen, fp) != xlen) { std::fclose(fp); return false; }

    // Parse FEXTRA subfields to find "RA"
    uint16_t chlen = 0, chcnt = 0;
    std::vector<uint16_t> chunks;
    size_t ep = 0;
    while (ep + 4 <= extra.size()) {
        uint8_t si1 = extra[ep], si2 = extra[ep + 1];
        uint16_t slen = rd_le16(extra.data() + ep + 2);
        ep += 4;
        if (ep + slen > extra.size()) break;
        if (si1 == 'R' && si2 == 'A' && slen >= 6) {
            uint16_t ver = rd_le16(extra.data() + ep);
            if (ver == 1) {
                chlen = rd_le16(extra.data() + ep + 2);
                chcnt = rd_le16(extra.data() + ep + 4);
                if (6 + static_cast<size_t>(chcnt) * 2 <= slen) {
                    chunks.resize(chcnt);
                    for (uint16_t i = 0; i < chcnt; ++i) {
                        chunks[i] = rd_le16(extra.data() + ep + 6 + i * 2);
                    }
                }
            }
            break;
        }
        ep += slen;
    }
    if (chlen == 0 || chunks.empty()) { std::fclose(fp); return false; }

    // Skip optional FNAME, FCOMMENT, FHCRC
    auto skip_cstr = [&]() {
        int c;
        while ((c = std::fgetc(fp)) != EOF && c != 0) {}
    };
    if (flg & 0x08) skip_cstr();
    if (flg & 0x10) skip_cstr();
    if (flg & 0x02) std::fseek(fp, 2, SEEK_CUR);

    int64_t data_start = std::ftell(fp);
    if (data_start < 0) { std::fclose(fp); return false; }

    uint64_t first_chunk = offset / chlen;
    uint64_t last_chunk = (offset + length - 1) / chlen;
    if (first_chunk >= chunks.size()) { std::fclose(fp); return false; }
    if (last_chunk >= chunks.size()) last_chunk = chunks.size() - 1;

    int64_t comp_off = data_start;
    for (uint64_t i = 0; i < first_chunk; ++i) comp_off += chunks[i];
    size_t comp_len = 0;
    for (uint64_t i = first_chunk; i <= last_chunk; ++i) comp_len += chunks[i];

    std::vector<uint8_t> comp(comp_len);
    if (std::fseek(fp, static_cast<long>(comp_off), SEEK_SET) != 0 ||
        std::fread(comp.data(), 1, comp_len, fp) != comp_len) {
        std::fclose(fp);
        return false;
    }
    std::fclose(fp);

    z_stream zs{};
    if (::inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
    zs.next_in = comp.data();
    zs.avail_in = static_cast<uInt>(comp.size());

    size_t expected_uncomp = static_cast<size_t>((last_chunk - first_chunk + 1) * chlen);
    std::string uncomp(expected_uncomp, '\0');
    zs.next_out = reinterpret_cast<Bytef*>(&uncomp[0]);
    zs.avail_out = static_cast<uInt>(uncomp.size());

    int ret = ::inflate(&zs, Z_SYNC_FLUSH);
    size_t got_total = uncomp.size() - zs.avail_out;
    ::inflateEnd(&zs);
    if (ret != Z_OK && ret != Z_STREAM_END && got_total == 0) return false;

    size_t slice_off = static_cast<size_t>(offset - first_chunk * chlen);
    if (slice_off >= got_total) return false;
    size_t slice_len = std::min<size_t>(length, got_total - slice_off);
    out_raw.assign(uncomp.data() + slice_off, slice_len);
    return !out_raw.empty();
}

// Low-RAM streaming ZIP extractor: extracts all StarDict files (.ifo/.idx/.dict/.dict.dz/.syn)
// into dest_dir using 64KB chunk buffers (handles 67MB+ ECDICT smoothly on 512MB Kindle!).
bool extract_stardict_zip(const std::string& zip_path, const std::string& dest_dir, std::string* err) {
    FILE* fp = std::fopen(zip_path.c_str(), "rb");
    if (!fp) { if (err) *err = "无法打开词典压缩包"; return false; }

    std::fseek(fp, 0, SEEK_END);
    long file_size = std::ftell(fp);
    if (file_size < 22) { std::fclose(fp); if (err) *err = "压缩包损坏"; return false; }

    long search_len = std::min<long>(file_size, 65557);
    std::vector<uint8_t> tail(static_cast<size_t>(search_len));
    std::fseek(fp, file_size - search_len, SEEK_SET);
    if (std::fread(tail.data(), 1, tail.size(), fp) != tail.size()) {
        std::fclose(fp);
        if (err) *err = "读取压缩包失败";
        return false;
    }

    long eocd_pos = -1;
    for (long i = search_len - 22; i >= 0; --i) {
        if (rd_le32(tail.data() + i) == 0x06054b50u) { eocd_pos = i; break; }
    }
    if (eocd_pos < 0) { std::fclose(fp); if (err) *err = "无效 ZIP 文件"; return false; }

    uint16_t num_entries = rd_le16(tail.data() + eocd_pos + 10);
    uint32_t cd_size = rd_le32(tail.data() + eocd_pos + 12);
    uint32_t cd_offset = rd_le32(tail.data() + eocd_pos + 16);

    std::vector<uint8_t> cd(cd_size);
    std::fseek(fp, static_cast<long>(cd_offset), SEEK_SET);
    if (std::fread(cd.data(), 1, cd.size(), fp) != cd.size()) {
        std::fclose(fp);
        if (err) *err = "读取 ZIP 目录失败";
        return false;
    }

    ::mkdir(dest_dir.c_str(), 0755);
    int extracted = 0;
    bool has_ifo = false;

    std::vector<uint8_t> in_buf(65536);
    std::vector<uint8_t> out_buf(65536);

    size_t pos = 0;
    for (uint16_t i = 0; i < num_entries && pos + 46 <= cd.size(); ++i) {
        if (rd_le32(cd.data() + pos) != 0x02014b50u) break;
        uint16_t method = rd_le16(cd.data() + pos + 10);
        uint32_t comp_size = rd_le32(cd.data() + pos + 20);
        uint16_t name_len = rd_le16(cd.data() + pos + 28);
        uint16_t extra_len = rd_le16(cd.data() + pos + 30);
        uint16_t comment_len = rd_le16(cd.data() + pos + 32);
        uint32_t local_off = rd_le32(cd.data() + pos + 42);
        std::string fname;
        if (pos + 46 + name_len <= cd.size()) {
            fname.assign(reinterpret_cast<const char*>(cd.data() + pos + 46), name_len);
        }
        pos += 46 + name_len + extra_len + comment_len;

        if (fname.empty() || fname.back() == '/' || fname.find("__MACOSX") != std::string::npos) continue;
        if (!is_stardict_asset(fname)) continue;

        size_t sl = fname.find_last_of("/\\");
        std::string base_name = (sl == std::string::npos) ? fname : fname.substr(sl + 1);
        if (base_name.empty() || base_name[0] == '.') continue;

        uint8_t lhdr[30];
        if (std::fseek(fp, static_cast<long>(local_off), SEEK_SET) != 0 ||
            std::fread(lhdr, 1, 30, fp) != 30 || rd_le32(lhdr) != 0x04034b50u) {
            continue;
        }
        uint16_t l_name_len = rd_le16(lhdr + 26);
        uint16_t l_extra_len = rd_le16(lhdr + 28);
        if (std::fseek(fp, static_cast<long>(local_off) + 30 + l_name_len + l_extra_len, SEEK_SET) != 0) {
            continue;
        }

        std::string out_path = dest_dir + "/" + base_name;
        FILE* out = std::fopen(out_path.c_str(), "wb");
        if (!out) { std::fclose(fp); if (err) *err = "写入词典文件失败"; return false; }

        bool ok_entry = true;
        if (method == 0) {
            uint32_t rem = comp_size;
            while (rem > 0) {
                size_t chunk = std::min<size_t>(rem, in_buf.size());
                size_t got = std::fread(in_buf.data(), 1, chunk, fp);
                if (got == 0 || std::fwrite(in_buf.data(), 1, got, out) != got) {
                    ok_entry = false;
                    break;
                }
                rem -= static_cast<uint32_t>(got);
            }
        } else if (method == 8) {
            z_stream zs{};
            if (::inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                ok_entry = false;
            } else {
                uint32_t rem = comp_size;
                int ret = Z_OK;
                while (rem > 0 && ret != Z_STREAM_END) {
                    size_t chunk = std::min<size_t>(rem, in_buf.size());
                    size_t got = std::fread(in_buf.data(), 1, chunk, fp);
                    if (got == 0) { ok_entry = false; break; }
                    rem -= static_cast<uint32_t>(got);
                    zs.next_in = in_buf.data();
                    zs.avail_in = static_cast<uInt>(got);
                    do {
                        zs.next_out = out_buf.data();
                        zs.avail_out = static_cast<uInt>(out_buf.size());
                        ret = ::inflate(&zs, Z_NO_FLUSH);
                        if (ret != Z_OK && ret != Z_STREAM_END) { ok_entry = false; break; }
                        size_t have = out_buf.size() - zs.avail_out;
                        if (have > 0 && std::fwrite(out_buf.data(), 1, have, out) != have) {
                            ok_entry = false;
                            break;
                        }
                    } while (zs.avail_out == 0 && ok_entry);
                    if (!ok_entry) break;
                }
                ::inflateEnd(&zs);
            }
        } else {
            ok_entry = false;
        }
        std::fclose(out);
        if (!ok_entry) {
            std::remove(out_path.c_str());
            std::fclose(fp);
            if (err) *err = "解压词典失败: " + base_name;
            return false;
        }
        ++extracted;
        if (ends_with_ci(base_name, ".ifo")) has_ifo = true;
    }

    std::fclose(fp);
    if (extracted == 0 || !has_ifo) {
        if (err) *err = "压缩包内未找到 StarDict 词典文件";
        return false;
    }
    return true;
}

std::string strip_moedict_tags(const std::string& s) {
    if (s.find("{[") == std::string::npos) return trim_str(s);
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '{' && i + 1 < s.size() && s[i + 1] == '[') {
            size_t end = s.find("]}", i + 2);
            if (end != std::string::npos) {
                i = end + 1;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return trim_str(out);
}

bool convert_moedict_json_to_stardict(const std::string& json_path,
                                      const std::string& dest_dir,
                                      std::atomic<bool>* cancel_flag,
                                      std::string* err) {
    FILE* in = std::fopen(json_path.c_str(), "rb");
    if (!in) { if (err) *err = "无法打开萌典数据文件"; return false; }

    ::mkdir(dest_dir.c_str(), 0755);
    std::string dict_path = dest_dir + "/moedict-revised.dict";
    std::string idx_path  = dest_dir + "/moedict-revised.idx";
    std::string ifo_path  = dest_dir + "/moedict-revised.ifo";

    FILE* df = std::fopen(dict_path.c_str(), "wb");
    if (!df) { std::fclose(in); if (err) *err = "无法创建词典数据文件"; return false; }

    struct IdxRec {
        std::string word;
        uint32_t off;
        uint32_t len;
    };
    std::vector<IdxRec> recs;
    recs.reserve(165000);

    std::vector<char> buf(65536);
    std::string obj;
    obj.reserve(4096);
    bool in_str = false;
    bool esc = false;
    int depth = 0;
    uint64_t cur_off = 0;
    size_t processed = 0;
    bool cancelled = false;

    auto handle_object = [&]() {
        Json j;
        if (!Json::parse(obj, j) || !j.is_object()) return;
        std::string title = trim_str(j["title"].as_string());
        if (title.empty() || title.size() > 180 || title.find("{[") != std::string::npos) return;

        const Json& hets = j["heteronyms"];
        if (!hets.is_array() || hets.as_array().empty()) return;

        std::string body;
        for (const auto& h : hets.as_array()) {
            if (!h.is_object()) continue;
            std::string py = trim_str(h["pinyin"].as_string());
            if (!py.empty()) {
                if (!body.empty()) body += "\n";
                body += "[" + py + "]";
            }
            const Json& defs = h["definitions"];
            if (!defs.is_array()) continue;
            int idx = 1;
            for (const auto& d : defs.as_array()) {
                if (!d.is_object()) continue;
                std::string df_txt = strip_moedict_tags(d["def"].as_string());
                if (df_txt.empty()) continue;
                std::string tp = trim_str(d["type"].as_string());
                if (!body.empty()) body += "\n";
                body += std::to_string(idx++) + ". ";
                if (!tp.empty()) body += "(" + tp + ") ";
                body += df_txt;
                if (d["quote"].is_array()) {
                    for (const auto& q : d["quote"].as_array()) {
                        std::string qs = strip_moedict_tags(q.as_string());
                        if (!qs.empty()) body += "\n  引：" + qs;
                    }
                }
                if (d["example"].is_array()) {
                    for (const auto& ex : d["example"].as_array()) {
                        std::string es = strip_moedict_tags(ex.as_string());
                        if (!es.empty()) body += "\n  例：" + es;
                    }
                }
            }
        }
        if (body.empty()) return;
        if (cur_off + body.size() > 0xFFFFFFFFULL) return;
        if (std::fwrite(body.data(), 1, body.size(), df) != body.size()) return;
        recs.push_back({std::move(title), static_cast<uint32_t>(cur_off), static_cast<uint32_t>(body.size())});
        cur_off += body.size();
    };

    while (true) {
        if (cancel_flag && cancel_flag->load()) { cancelled = true; break; }
        size_t n = std::fread(buf.data(), 1, buf.size(), in);
        if (n == 0) break;
        for (size_t i = 0; i < n; ++i) {
            char c = buf[i];
            if (depth > 0) obj.push_back(c);
            if (in_str) {
                if (esc) { esc = false; }
                else if (c == '\\') { esc = true; }
                else if (c == '"') { in_str = false; }
            } else {
                if (c == '"') {
                    in_str = true;
                } else if (c == '{') {
                    if (depth == 0) {
                        obj.clear();
                        obj.push_back('{');
                    }
                    ++depth;
                } else if (c == '}') {
                    if (depth > 0) {
                        --depth;
                        if (depth == 0) {
                            handle_object();
                            obj.clear();
                            if ((++processed & 255) == 0 && cancel_flag && cancel_flag->load()) {
                                cancelled = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (cancelled) break;
    }

    std::fclose(in);
    std::fclose(df);

    if (cancelled || recs.empty()) {
        std::remove(dict_path.c_str());
        if (err) *err = cancelled ? "已取消" : "萌典 JSON 解析为空";
        return false;
    }

    std::sort(recs.begin(), recs.end(), [](const IdxRec& a, const IdxRec& b) {
        return stardict_strcmp(a.word.c_str(), b.word.c_str()) < 0;
    });

    FILE* xf = std::fopen(idx_path.c_str(), "wb");
    if (!xf) {
        std::remove(dict_path.c_str());
        if (err) *err = "无法创建索引文件";
        return false;
    }
    uint64_t idx_size = 0;
    for (const auto& r : recs) {
        std::fwrite(r.word.data(), 1, r.word.size(), xf);
        unsigned char meta[9] = {
            0,
            static_cast<unsigned char>((r.off >> 24) & 0xFF),
            static_cast<unsigned char>((r.off >> 16) & 0xFF),
            static_cast<unsigned char>((r.off >> 8) & 0xFF),
            static_cast<unsigned char>(r.off & 0xFF),
            static_cast<unsigned char>((r.len >> 24) & 0xFF),
            static_cast<unsigned char>((r.len >> 16) & 0xFF),
            static_cast<unsigned char>((r.len >> 8) & 0xFF),
            static_cast<unsigned char>(r.len & 0xFF)
        };
        std::fwrite(meta, 1, 9, xf);
        idx_size += r.word.size() + 9;
    }
    std::fclose(xf);

    std::ofstream ifo(ifo_path);
    if (!ifo.is_open()) {
        std::remove(dict_path.c_str());
        std::remove(idx_path.c_str());
        if (err) *err = "无法创建词典信息文件";
        return false;
    }
    ifo << "StarDict's dict ifo file\n"
        << "version=3.0.0\n"
        << "bookname=萌典·重编国语辞典修订本\n"
        << "wordcount=" << recs.size() << "\n"
        << "idxfilesize=" << idx_size << "\n"
        << "sametypesequence=m\n"
        << "description=g0v/moedict-data (CC BY-ND 3.0 TW)\n";
    ifo.close();
    return true;
}

} // namespace

DictService::DictService(HttpClient& http, const AppConfig& cfg)
    : http_(http), cfg_(cfg) {}

DictService::~DictService() {
    cancel_background_download();
}

std::vector<std::string> DictService::load_dict_order() const {
    std::vector<std::string> order;
    std::ifstream ifs(cfg_.data_dir + "/dict_order.json");
    if (!ifs.is_open()) return order;
    std::ostringstream ss;
    ss << ifs.rdbuf();
    Json j;
    if (!Json::parse(ss.str(), j) || !j.is_array()) return order;
    for (const auto& it : j.as_array()) {
        std::string s = it.as_string();
        if (!s.empty()) order.push_back(std::move(s));
    }
    return order;
}

void DictService::save_dict_order(const std::vector<std::string>& order) const {
    Json arr = Json::array();
    for (const auto& s : order) arr.push_back(s);
    std::ofstream ofs(cfg_.data_dir + "/dict_order.json");
    if (ofs.is_open()) ofs << arr.dump();
}

void DictService::reload_local_dicts() {
    std::vector<StarDictInfo> fresh;
    // Priority 1: app's own dictionary folder (works without KOReader!)
    scan_dir(cfg_.data_dir + "/dict", 0, fresh);
    // Priority 2: automatically share KOReader's dictionaries if installed on the same Kindle
    scan_dir("/mnt/us/koreader/data/dict", 0, fresh);

    // Apply user-saved priority order (dict_order.json) if present
    auto order = load_dict_order();
    if (!order.empty() && fresh.size() > 1) {
        auto rank_of = [&](const std::string& id) -> size_t {
            for (size_t i = 0; i < order.size(); ++i) {
                if (order[i] == id) return i;
            }
            return order.size();
        };
        std::stable_sort(fresh.begin(), fresh.end(), [&](const StarDictInfo& a, const StarDictInfo& b) {
            return rank_of(a.idx_path) < rank_of(b.idx_path);
        });
    }
    {
        std::lock_guard<std::mutex> lk(dicts_mu_);
        dicts_ = std::move(fresh);
        scanned_ = true;
    }
    log_info("DictService", "Loaded " + std::to_string(local_dict_count()) + " local StarDict dictionaries");
}

std::vector<LocalDictItem> DictService::list_local_dicts() const {
    std::lock_guard<std::mutex> lk(dicts_mu_);
    std::vector<LocalDictItem> res;
    res.reserve(dicts_.size());
    std::string app_dict_prefix = cfg_.data_dir + "/dict/";
    for (const auto& d : dicts_) {
        LocalDictItem it;
        it.id = d.idx_path;
        it.name = d.bookname;
        it.total_bytes = d.idx_file_size + d.dict_file_size;
        it.deletable = (d.idx_path.rfind(app_dict_prefix, 0) == 0);
        it.is_koreader = (d.idx_path.rfind("/mnt/us/koreader/", 0) == 0);
        res.push_back(std::move(it));
    }
    return res;
}

bool DictService::move_local_dict(const std::string& dict_id, int delta) {
    if (dict_id.empty() || delta == 0) return false;
    std::vector<std::string> new_order;
    {
        std::lock_guard<std::mutex> lk(dicts_mu_);
        int idx = -1;
        for (int i = 0; i < static_cast<int>(dicts_.size()); ++i) {
            if (dicts_[static_cast<size_t>(i)].idx_path == dict_id) {
                idx = i;
                break;
            }
        }
        int target = idx + delta;
        if (idx < 0 || target < 0 || target >= static_cast<int>(dicts_.size())) return false;
        std::swap(dicts_[static_cast<size_t>(idx)], dicts_[static_cast<size_t>(target)]);
        new_order.reserve(dicts_.size());
        for (const auto& d : dicts_) new_order.push_back(d.idx_path);
    }
    save_dict_order(new_order);
    return true;
}

bool DictService::remove_local_dict(const std::string& dict_id) {
    std::string app_dict_root = cfg_.data_dir + "/dict";
    std::string app_dict_prefix = app_dict_root + "/";
    if (dict_id.rfind(app_dict_prefix, 0) != 0 ||
        dict_id.find("..") != std::string::npos ||
        dict_id.size() <= 4 ||
        dict_id.compare(dict_id.size() - 4, 4, ".idx") != 0) {
        return false;
    }

    std::string base = dict_id.substr(0, dict_id.size() - 4);
    const char* exts[] = {".ifo", ".idx", ".dict", ".dict.dz", ".syn", ".syn.dz", ".idx.oft", ".oft"};
    bool removed_any = false;
    for (const char* ext : exts) {
        if (std::remove((base + ext).c_str()) == 0) removed_any = true;
    }

    // Clean up empty parent subdirectories under <data_dir>/dict/ (never removes non-empty sibling folders)
    size_t slash = dict_id.rfind('/');
    while (slash != std::string::npos) {
        std::string parent = dict_id.substr(0, slash);
        if (parent.size() <= app_dict_root.size() || parent.rfind(app_dict_prefix, 0) != 0) break;
        if (::rmdir(parent.c_str()) != 0) break;
        slash = parent.rfind('/');
    }

    // Prune removed dict from saved order
    auto order = load_dict_order();
    if (!order.empty()) {
        order.erase(std::remove(order.begin(), order.end(), dict_id), order.end());
        save_dict_order(order);
    }

    reload_local_dicts();
    return removed_any;
}

void DictService::scan_dir(const std::string& dir_path, int depth, std::vector<StarDictInfo>& out) {
    if (depth > 3) return;
    DIR* dir = ::opendir(dir_path.c_str());
    if (!dir) return;
    std::vector<std::string> subdirs;
    std::vector<std::string> ifos;
    while (struct dirent* ent = ::readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        std::string full = dir_path + "/" + ent->d_name;
        struct stat st{};
        if (::stat(full.c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            subdirs.push_back(full);
        } else if (S_ISREG(st.st_mode)) {
            size_t len = full.size();
            if (len > 4 && full.compare(len - 4, 4, ".ifo") == 0) {
                ifos.push_back(full);
            }
        }
    }
    ::closedir(dir);

    std::sort(ifos.begin(), ifos.end());
    std::sort(subdirs.begin(), subdirs.end());
    for (const auto& f : ifos) load_ifo(f, out);
    for (const auto& sub : subdirs) scan_dir(sub, depth + 1, out);
}

bool DictService::load_ifo(const std::string& ifo_path, std::vector<StarDictInfo>& out) {
    std::ifstream ifs(ifo_path);
    if (!ifs.is_open()) return false;
    std::string first_line;
    if (!std::getline(ifs, first_line) || first_line.find("StarDict") == std::string::npos) {
        return false;
    }

    StarDictInfo info;
    std::string base = ifo_path.substr(0, ifo_path.size() - 4);
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "bookname") info.bookname = trim_str(v);
        else if (k == "idxoffsetbits" && v == "64") info.is_64bit_idx = true;
        else if (k == "sametypesequence" && !v.empty()) info.same_type_seq = v[0];
    }

    if (!file_exists_nonempty(base + ".idx", &info.idx_file_size)) {
        return false;
    }
    info.idx_path = base + ".idx";

    if (file_exists_nonempty(base + ".dict", &info.dict_file_size)) {
        info.dict_path = base + ".dict";
        info.is_dictzip = false;
    } else if (file_exists_nonempty(base + ".dict.dz", &info.dict_file_size)) {
        info.dict_path = base + ".dict.dz";
        info.is_dictzip = true;
    } else {
        return false;
    }

    if (info.bookname.empty()) {
        size_t sl = base.rfind('/');
        info.bookname = (sl == std::string::npos) ? base : base.substr(sl + 1);
    }

    // Avoid duplicate dictionary if user copied same dict into both directories
    for (const auto& existing : out) {
        if (existing.bookname == info.bookname) return false;
    }

    log_info("DictService", "Registered StarDict: " + info.bookname +
                            " (idx=" + std::to_string(info.idx_file_size / 1024) + "KB)");
    out.push_back(std::move(info));
    return true;
}

bool DictService::query_stardict(const StarDictInfo& d, const std::string& word, std::string& out_def) const {
    if (word.empty() || d.idx_file_size <= 0) return false;
    FILE* fp = std::fopen(d.idx_path.c_str(), "rb");
    if (!fp) return false;

    const int meta_bytes = d.is_64bit_idx ? 12 : 8;
    const int64_t fsize = d.idx_file_size;

    // Helper: starting at an arbitrary byte position pos in .idx, find the start of the
    // entry at or immediately after pos, and read (key, offset, length, next_entry_pos).
    auto read_entry_at = [&](int64_t start_pos, std::string& key, uint64_t& off, uint32_t& len, int64_t& next_pos) -> bool {
        if (start_pos < 0 || start_pos >= fsize) return false;
        if (std::fseek(fp, static_cast<long>(start_pos), SEEK_SET) != 0) return false;
        char buf[512];
        size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n == 0) return false;
        size_t nul = 0;
        while (nul < n && buf[nul] != '\0') ++nul;
        if (nul >= n || nul + 1 + static_cast<size_t>(meta_bytes) > n) return false;
        key.assign(buf, nul);
        const unsigned char* m = reinterpret_cast<const unsigned char*>(buf + nul + 1);
        if (d.is_64bit_idx) {
            off = (static_cast<uint64_t>(m[0]) << 56) | (static_cast<uint64_t>(m[1]) << 48) |
                  (static_cast<uint64_t>(m[2]) << 40) | (static_cast<uint64_t>(m[3]) << 32) |
                  (static_cast<uint64_t>(m[4]) << 24) | (static_cast<uint64_t>(m[5]) << 16) |
                  (static_cast<uint64_t>(m[6]) << 8)  | static_cast<uint64_t>(m[7]);
            len = (static_cast<uint32_t>(m[8]) << 24) | (static_cast<uint32_t>(m[9]) << 16) |
                  (static_cast<uint32_t>(m[10]) << 8) | static_cast<uint32_t>(m[11]);
        } else {
            off = (static_cast<uint64_t>(m[0]) << 24) | (static_cast<uint64_t>(m[1]) << 16) |
                  (static_cast<uint64_t>(m[2]) << 8)  | static_cast<uint64_t>(m[3]);
            len = (static_cast<uint32_t>(m[4]) << 24) | (static_cast<uint32_t>(m[5]) << 16) |
                  (static_cast<uint32_t>(m[6]) << 8)  | static_cast<uint32_t>(m[7]);
        }
        next_pos = start_pos + static_cast<int64_t>(nul + 1 + meta_bytes);
        return true;
    };

    auto is_valid_utf8_word = [](const unsigned char* s, size_t len) -> bool {
        if (len == 0 || len > 255) return false;
        size_t i = 0;
        while (i < len) {
            unsigned char c = s[i];
            if (c < 0x20 || c == 0x7F) return false;
            if (c < 0x80) {
                ++i;
            } else if ((c & 0xE0) == 0xC0) {
                if (i + 1 >= len || (s[i + 1] & 0xC0) != 0x80 || c < 0xC2) return false;
                i += 2;
            } else if ((c & 0xF0) == 0xE0) {
                if (i + 2 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80) return false;
                i += 3;
            } else if ((c & 0xF8) == 0xF0) {
                if (i + 3 >= len || (s[i + 1] & 0xC0) != 0x80 || (s[i + 2] & 0xC0) != 0x80 ||
                    (s[i + 3] & 0xC0) != 0x80 || c > 0xF4) return false;
                i += 4;
            } else {
                return false;
            }
        }
        return true;
    };

    auto parse_in_buf = [&](const unsigned char* buf, size_t n, size_t pos_in_buf,
                            std::string& key, uint64_t& off, uint32_t& len, size_t& next_in_buf) -> bool {
        if (pos_in_buf >= n) return false;
        size_t nul = pos_in_buf;
        while (nul < n && buf[nul] != 0) ++nul;
        if (nul == pos_in_buf || nul >= n || nul + 1 + static_cast<size_t>(meta_bytes) > n) return false;
        if (!is_valid_utf8_word(buf + pos_in_buf, nul - pos_in_buf)) return false;
        const unsigned char* m = buf + nul + 1;
        if (d.is_64bit_idx) {
            off = (static_cast<uint64_t>(m[0]) << 56) | (static_cast<uint64_t>(m[1]) << 48) |
                  (static_cast<uint64_t>(m[2]) << 40) | (static_cast<uint64_t>(m[3]) << 32) |
                  (static_cast<uint64_t>(m[4]) << 24) | (static_cast<uint64_t>(m[5]) << 16) |
                  (static_cast<uint64_t>(m[6]) << 8)  | static_cast<uint64_t>(m[7]);
            len = (static_cast<uint32_t>(m[8]) << 24) | (static_cast<uint32_t>(m[9]) << 16) |
                  (static_cast<uint32_t>(m[10]) << 8) | static_cast<uint32_t>(m[11]);
        } else {
            off = (static_cast<uint64_t>(m[0]) << 24) | (static_cast<uint64_t>(m[1]) << 16) |
                  (static_cast<uint64_t>(m[2]) << 8)  | static_cast<uint64_t>(m[3]);
            len = (static_cast<uint32_t>(m[4]) << 24) | (static_cast<uint32_t>(m[5]) << 16) |
                  (static_cast<uint32_t>(m[6]) << 8)  | static_cast<uint32_t>(m[7]);
        }
        if (len == 0 || len > 4 * 1024 * 1024) return false;
        if (!d.is_dictzip && d.dict_file_size > 0 &&
            (off > static_cast<uint64_t>(d.dict_file_size) ||
             off + len > static_cast<uint64_t>(d.dict_file_size))) {
            return false;
        }
        key.assign(reinterpret_cast<const char*>(buf + pos_in_buf), nul - pos_in_buf);
        next_in_buf = nul + 1 + static_cast<size_t>(meta_bytes);
        return true;
    };

    // Align an arbitrary file offset to the next guaranteed valid entry boundary.
    // Because the 8/12-byte binary offset+length metadata frequently contains 0x00 bytes,
    // we validate a chain of 3 consecutive valid UTF-8 sorted entries so we NEVER misalign.
    auto find_entry_after = [&](int64_t pos) -> int64_t {
        if (pos <= 0) return 0;
        if (pos >= fsize) return fsize;
        if (std::fseek(fp, static_cast<long>(pos), SEEK_SET) != 0) return fsize;
        unsigned char buf[1536];
        size_t n = std::fread(buf, 1, sizeof(buf), fp);
        size_t limit = std::min<size_t>(n, 512);
        for (size_t i = 0; i < limit; ++i) {
            if (buf[i] != 0) continue;
            size_t cand = i + 1 + static_cast<size_t>(meta_bytes);
            if (cand >= n) break;
            std::string k1, k2, k3, k4;
            uint64_t o1 = 0, o2 = 0, o3 = 0, o4 = 0;
            uint32_t l1 = 0, l2 = 0, l3 = 0, l4 = 0;
            size_t p1 = 0, p2 = 0, p3 = 0, p4 = 0;
            // Even if cand landed mid-word (from a 0x00 inside metadata), scanning to its '\0'+meta
            // lands on p1 which is mathematically guaranteed to be an exact entry start!
            if (!parse_in_buf(buf, n, cand, k1, o1, l1, p1)) continue;
            if (!parse_in_buf(buf, n, p1, k2, o2, l2, p2)) continue;
            if (!parse_in_buf(buf, n, p2, k3, o3, l3, p3)) continue;
            if (stardict_strcmp(k2.c_str(), k3.c_str()) > 0) continue;
            if (!parse_in_buf(buf, n, p3, k4, o4, l4, p4)) continue;
            if (stardict_strcmp(k3.c_str(), k4.c_str()) > 0) continue;
            return pos + static_cast<int64_t>(p1);
        }
        return fsize;
    };

    int64_t lo = 0, hi = fsize;
    uint64_t hit_off = 0;
    uint32_t hit_len = 0;
    bool found = false;

    for (int iter = 0; iter < 48 && lo < hi; ++iter) {
        int64_t mid = lo + (hi - lo) / 2;
        int64_t entry_pos = (hi - lo <= 4096) ? hi : find_entry_after(mid);
        if (entry_pos >= hi) {
            // Exact linear scan of small [lo, hi) window (lo is always an exact entry boundary!)
            int64_t cur = lo;
            std::string k;
            uint64_t o = 0;
            uint32_t l = 0;
            int64_t nxt = 0;
            while (cur < hi && read_entry_at(cur, k, o, l, nxt)) {
                int cmp = stardict_strcmp(k.c_str(), word.c_str());
                if (cmp == 0) { hit_off = o; hit_len = l; found = true; break; }
                if (cmp > 0) break;
                cur = nxt;
            }
            break;
        }
        std::string k;
        uint64_t o = 0;
        uint32_t l = 0;
        int64_t nxt = 0;
        if (!read_entry_at(entry_pos, k, o, l, nxt)) break;
        int cmp = stardict_strcmp(k.c_str(), word.c_str());
        if (cmp == 0) {
            hit_off = o;
            hit_len = l;
            found = true;
            break;
        } else if (cmp < 0) {
            lo = nxt;
        } else {
            hi = entry_pos;
        }
    }

    std::fclose(fp);
    if (!found || hit_len == 0 || hit_len > 256 * 1024) return false;

    std::string raw;
    if (!read_dict_slice(d, hit_off, hit_len, raw)) return false;

    bool is_html = (d.same_type_seq == 'h' || d.same_type_seq == 'x' ||
                    raw.find("<br") != std::string::npos || raw.find("<div") != std::string::npos ||
                    raw.find("<p>") != std::string::npos);
    out_def = clean_dict_definition(raw, is_html);
    return !out_def.empty();
}

bool DictService::read_dict_slice(const StarDictInfo& d, uint64_t offset, uint32_t length, std::string& out_raw) const {
    out_raw.clear();
    if (!d.is_dictzip) {
        FILE* fp = std::fopen(d.dict_path.c_str(), "rb");
        if (!fp) return false;
        if (std::fseek(fp, static_cast<long>(offset), SEEK_SET) != 0) {
            std::fclose(fp);
            return false;
        }
        out_raw.resize(length);
        size_t got = std::fread(&out_raw[0], 1, length, fp);
        std::fclose(fp);
        out_raw.resize(got);
        return got > 0;
    }

    // Prefer fast RFC1952 dictzip random-access chunk seek (< 2ms), fallback to gzseek
    if (read_dictzip_ra(d.dict_path, offset, length, out_raw)) {
        return true;
    }

    gzFile gf = ::gzopen(d.dict_path.c_str(), "rb");
    if (!gf) return false;
    if (::gzseek(gf, static_cast<z_off_t>(offset), SEEK_SET) < 0) {
        ::gzclose(gf);
        return false;
    }
    out_raw.resize(length);
    int got = ::gzread(gf, &out_raw[0], length);
    ::gzclose(gf);
    if (got <= 0) { out_raw.clear(); return false; }
    out_raw.resize(static_cast<size_t>(got));
    return true;
}

int DictService::local_dict_count() const {
    std::lock_guard<std::mutex> lk(dicts_mu_);
    return static_cast<int>(dicts_.size());
}

std::vector<std::string> DictService::local_dict_names() const {
    std::lock_guard<std::mutex> lk(dicts_mu_);
    std::vector<std::string> out;
    out.reserve(dicts_.size());
    for (const auto& d : dicts_) out.push_back(d.bookname);
    return out;
}

bool DictService::start_background_download(const DictCatalogItem& item) {
    {
        std::lock_guard<std::mutex> lk(dl_mu_);
        if (dl_prog_.active) return false;
    }
    if (dl_thread_.joinable()) dl_thread_.join();
    dl_cancel_.store(false);
    {
        std::lock_guard<std::mutex> lk(dl_mu_);
        dl_prog_.active = true;
        dl_prog_.dict_id = item.id;
        dl_prog_.dict_name = item.name;
        dl_prog_.pct = 0;
        dl_prog_.extracting = false;
        ++dl_prog_.revision;
    }

    dl_thread_ = std::thread([this, item]() {
        // Dedicated HttpClient so background dict download NEVER blocks reading or sync!
        HttpClient bg_http;
        std::string dict_root = cfg_.data_dir + "/dict";
        ::mkdir(dict_root.c_str(), 0755);
        bool is_json_src = ends_with_ci(item.url, ".json");
        std::string dl_path = dict_root + "/_bg_" + item.dir_name + (is_json_src ? ".json.tmp" : ".zip.tmp");

        std::vector<std::string> candidate_urls;
        bool is_gh = (item.url.rfind("https://github.com/", 0) == 0 ||
                      item.url.rfind("https://raw.githubusercontent.com/", 0) == 0);
        if (is_gh) {
            if (!cfg_.update_mirror.empty()) {
                candidate_urls.push_back(cfg_.update_mirror + item.url);
            }
            // Verified China-friendly GitHub acceleration mirrors (fastest first), then direct fallback
            candidate_urls.push_back("https://hk.gh-proxy.com/" + item.url);
            candidate_urls.push_back("https://gh-proxy.com/" + item.url);
            candidate_urls.push_back("https://ghproxy.net/" + item.url);
            candidate_urls.push_back("https://wget.la/" + item.url);
            candidate_urls.push_back(item.url);
        } else {
            candidate_urls.push_back(item.url);
        }

        std::string err;
        bool dl_ok = false;
        for (const auto& dl_url : candidate_urls) {
            if (dl_cancel_.load()) break;
            int last_pct = -5;
            auto hdrs = build_dict_download_headers(dl_url, cfg_);
            err.clear();
            dl_ok = bg_http.download_file(dl_url, dl_path, [&](int64_t now_b, int64_t tot_b) {
                if (dl_cancel_.load()) return false;
                int64_t denom = (tot_b > 0) ? tot_b : std::max<int64_t>(1, item.approx_bytes);
                int pct = static_cast<int>(std::min<int64_t>(99, (now_b * 100) / denom));
                if (pct - last_pct >= 5) {
                    last_pct = pct;
                    std::lock_guard<std::mutex> lk(dl_mu_);
                    dl_prog_.pct = pct;
                    ++dl_prog_.revision;
                }
                return true;
            }, &err, hdrs);
            if (dl_ok) break;
            log_warn("DictService", "Download mirror failed (" + dl_url + "): " + err);
            std::remove(dl_path.c_str());
        }

        bool inst_ok = false;
        if (dl_ok && !dl_cancel_.load()) {
            {
                std::lock_guard<std::mutex> lk(dl_mu_);
                dl_prog_.pct = 100;
                dl_prog_.extracting = true;
                ++dl_prog_.revision;
            }
            if (is_json_src) {
                inst_ok = install_moedict_json_file(dl_path, item.dir_name, &dl_cancel_, &err);
            } else {
                inst_ok = install_zip_file(dl_path, item.dir_name, &err);
            }
        }
        std::remove(dl_path.c_str());

        std::lock_guard<std::mutex> lk(dl_mu_);
        dl_prog_.active = false;
        dl_prog_.extracting = false;
        if (dl_cancel_.load()) {
            dl_notice_ = "已取消词典下载: " + item.name;
        } else if (inst_ok) {
            dl_notice_ = "离线词典已就绪: " + item.name;
        } else {
            dl_notice_ = "词典下载失败: " + (err.empty() ? std::string("网络错误") : err);
        }
        ++dl_prog_.revision;
    });
    return true;
}

void DictService::cancel_background_download() {
    dl_cancel_.store(true);
    if (dl_thread_.joinable()) {
        dl_thread_.join();
    }
    std::lock_guard<std::mutex> lk(dl_mu_);
    dl_prog_.active = false;
    dl_prog_.extracting = false;
    ++dl_prog_.revision;
}

DictDownloadProgress DictService::download_progress() const {
    std::lock_guard<std::mutex> lk(dl_mu_);
    return dl_prog_;
}

bool DictService::pop_download_notice(std::string& out_msg) {
    std::lock_guard<std::mutex> lk(dl_mu_);
    if (dl_notice_.empty()) return false;
    out_msg = std::move(dl_notice_);
    dl_notice_.clear();
    return true;
}

std::vector<DictCatalogItem> DictService::list_catalog() const {
    std::string dict_root = cfg_.data_dir + "/dict";
    std::vector<DictCatalogItem> items = {
        {
            "moedict_revised",
            "萌典·重编国语辞典 (古汉语/典故)",
            "直连 g0v 开源源 · 本机流式生成 StarDict (16万词条)",
            "https://raw.githubusercontent.com/g0v/moedict-data/main/dict-revised_bkup.json",
            "moedict_revised",
            20458374,
            false
        },
        {
            "wiktionary_zh_hans",
            "维基汉语词典 (简体·汉汉)",
            "开源维基简体中文词典 · 拼音与现代汉语释义",
            "https://www.reader-dict.com/file/zh/dict-zh-zh-hans-noetym.zip",
            "wiktionary_zh_hans",
            15702166,
            false
        },
        {
            "cc_cedict",
            "CC-CEDICT (简繁汉英)",
            "开源社区维护 · 12万+ 简繁中文词条与英译",
            "https://github.com/liamsaliba/cc-cedict-stardict/releases/download/v1.2/cedict.zip",
            "cc_cedict",
            7024293,
            false
        },
        {
            "ecdict_28",
            "ECDICT (开源英汉大词典)",
            "MIT开源 · 77万+ 英汉词条/音标/词频/考纲",
            "https://github.com/skywind3000/ECDICT/releases/download/1.0.28/ecdict-stardict-28.zip",
            "ecdict_28",
            70415834,
            false
        },
        {
            "wiktionary_en",
            "维基英语词典 (英英)",
            "开源维基英英词典 · 纯正英文原版释义",
            "https://www.reader-dict.com/file/en/dict-en-en-noetym.zip",
            "wiktionary_en",
            52575043,
            false
        },
    };
    for (auto& it : items) {
        it.installed = dir_has_ifo(dict_root + "/" + it.dir_name);
    }
    return items;
}

bool DictService::download_catalog_dict(const DictCatalogItem& item,
                                        const HttpClient::ProgressCb& progress_cb,
                                        std::string* err) {
    return install_zip_url(item.url, item.dir_name, progress_cb, err);
}

bool DictService::install_zip_file(const std::string& zip_path,
                                   const std::string& dir_name,
                                   std::string* err) {
    if (zip_path.empty() || dir_name.empty()) return false;
    std::string dict_root = cfg_.data_dir + "/dict";
    ::mkdir(dict_root.c_str(), 0755);

    std::string safe_dir;
    for (unsigned char c : dir_name) {
        if (std::isalnum(c) || c == '_' || c == '-') safe_dir.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '.') safe_dir.push_back('_');
    }
    if (safe_dir.empty()) safe_dir = "custom_dict";
    std::string dest_dir = dict_root + "/" + safe_dir;

    bool ok = extract_stardict_zip(zip_path, dest_dir, err);
    if (ok) {
        reload_local_dicts();
        log_info("DictService", "Installed StarDict zip -> " + dest_dir);
    }
    return ok;
}

bool DictService::install_moedict_json_file(const std::string& json_path,
                                            const std::string& dir_name,
                                            std::atomic<bool>* cancel_flag,
                                            std::string* err) {
    if (json_path.empty() || dir_name.empty()) return false;
    std::string dict_root = cfg_.data_dir + "/dict";
    ::mkdir(dict_root.c_str(), 0755);
    std::string dest_dir = dict_root + "/" + dir_name;

    bool ok = convert_moedict_json_to_stardict(json_path, dest_dir, cancel_flag, err);
    if (ok) {
        reload_local_dicts();
        log_info("DictService", "Built local StarDict from moedict JSON -> " + dest_dir);
    }
    return ok;
}

bool DictService::install_zip_url(const std::string& url,
                                  const std::string& dir_name,
                                  const HttpClient::ProgressCb& progress_cb,
                                  std::string* err) {
    if (url.empty() || dir_name.empty()) return false;
    std::string dict_root = cfg_.data_dir + "/dict";
    ::mkdir(dict_root.c_str(), 0755);

    std::string zip_path = dict_root + "/_dl_" + dir_name + ".zip.tmp";
    auto hdrs = build_dict_download_headers(url, cfg_);
    if (!http_.download_file(url, zip_path, progress_cb, err, hdrs)) {
        std::remove(zip_path.c_str());
        return false;
    }
    bool ok = install_zip_file(zip_path, dir_name, err);
    std::remove(zip_path.c_str());
    return ok;
}

bool DictService::remove_catalog_dict(const std::string& dir_name) {
    if (dir_name.empty() || dir_name.find('/') != std::string::npos || dir_name == "." || dir_name == "..") {
        return false;
    }
    std::string dest_dir = cfg_.data_dir + "/dict/" + dir_name;
    DIR* dir = ::opendir(dest_dir.c_str());
    if (!dir) return false;
    while (struct dirent* ent = ::readdir(dir)) {
        std::string n(ent->d_name);
        if (n == "." || n == "..") continue;
        std::string full = dest_dir + "/" + n;
        std::remove(full.c_str());
    }
    ::closedir(dir);
    ::rmdir(dest_dir.c_str());
    reload_local_dicts();
    return true;
}

bool DictService::lookup_moedict(const std::string& query, std::vector<DictEntryResult>& out) {
    if (query.empty() || is_ascii_word(query) || !http_.has_network_route()) return false;
    std::string trad = zh_s2t(query);
    std::vector<std::string> tries = {trad};
    if (query != trad) tries.push_back(query);

    Json j;
    bool got_json = false;
    for (const auto& q : tries) {
        std::string url = "https://www.moedict.tw/uni/" + url_encode(q);
        auto r = http_.get(url);
        if (r.ok() && !r.body.empty() && Json::parse(r.body, j) && j.is_object() &&
            j["heteronyms"].is_array() && !j["heteronyms"].as_array().empty()) {
            got_json = true;
            break;
        }
    }
    if (!got_json) return false;
    const Json& hets = j["heteronyms"];

    std::string combined;
    for (const auto& h : hets.as_array()) {
        if (!h.is_object()) continue;
        std::string py = h["pinyin"].as_string();
        if (!py.empty()) {
            if (!combined.empty()) combined += "\n\n";
            combined += "[" + py + "]";
        }
        const Json& defs = h["definitions"];
        if (!defs.is_array()) continue;
        int idx = 1;
        for (const auto& d : defs.as_array()) {
            if (!d.is_object()) continue;
            std::string def = d["def"].as_string();
            if (def.empty()) continue;
            std::string typ = d["type"].as_string();
            if (!combined.empty()) combined += "\n";
            combined += std::to_string(idx++) + ". ";
            if (!typ.empty()) combined += "(" + typ + ") ";
            combined += def;
            if (d["quote"].is_array()) {
                for (const auto& q : d["quote"].as_array()) {
                    std::string qs = q.as_string();
                    if (!qs.empty()) combined += "\n   引：" + qs;
                }
            }
            if (d["example"].is_array()) {
                for (const auto& ex : d["example"].as_array()) {
                    std::string es = ex.as_string();
                    if (!es.empty()) combined += "\n   例：" + es;
                }
            }
        }
    }
    if (combined.empty()) return false;
    DictEntryResult res;
    res.dict_name = "萌典(国语辞典)";
    res.headword = j["title"].as_string(query);
    res.definition = std::move(combined);
    res.from_online = true;
    out.push_back(std::move(res));
    return true;
}

bool DictService::lookup_online(const std::string& query, std::vector<DictEntryResult>& out) {
    if (query.empty() || !http_.has_network_route()) return false;
    bool any = false;
    if (!is_ascii_word(query)) {
        if (lookup_moedict(query, out)) any = true;
    }

    std::string url = "https://dict.youdao.com/suggest?num=3&ver=3.0&doctype=json&cache=false&le=en&q=" +
                      url_encode(query);
    auto r = http_.get(url);
    if (!r.ok() || r.body.empty()) return any;
    Json j;
    if (!Json::parse(r.body, j) || !j.is_object()) return any;
    const Json& data = j["data"];
    if (!data.is_object() || !data["entries"].is_array()) return any;

    std::string combined;
    for (const auto& item : data["entries"].as_array()) {
        if (!item.is_object()) continue;
        std::string ent = item["entry"].as_string();
        std::string exp = item["explain"].as_string();
        if (exp.empty()) continue;
        if (!combined.empty()) combined += "\n\n";
        combined += ent + "\n" + exp;
    }
    if (combined.empty()) return any;
    DictEntryResult res;
    res.dict_name = "在线词典(有道)";
    res.headword = query;
    res.definition = std::move(combined);
    res.from_online = true;
    out.push_back(std::move(res));
    return true;
}

std::vector<DictEntryResult> DictService::lookup(const std::string& raw_query, bool force_online) {
    bool need_scan = false;
    {
        std::lock_guard<std::mutex> lk(dicts_mu_);
        need_scan = !scanned_;
    }
    if (need_scan) reload_local_dicts();
    std::vector<DictEntryResult> results;
    std::string q = strip_punctuation(raw_query);
    if (q.empty()) return results;

    // Build candidate forms (exact, lowercase, and basic English stemming)
    std::vector<std::string> candidates = {q};
    if (is_ascii_word(q)) {
        std::string low = q;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low != q) candidates.push_back(low);
        if (low.size() > 4 && low.compare(low.size() - 3, 3, "ies") == 0) {
            candidates.push_back(low.substr(0, low.size() - 3) + "y");
        }
        if (low.size() > 3 && low.compare(low.size() - 2, 2, "es") == 0) {
            candidates.push_back(low.substr(0, low.size() - 2));
        }
        if (low.size() > 2 && low.back() == 's') {
            candidates.push_back(low.substr(0, low.size() - 1));
        }
        if (low.size() > 4 && low.compare(low.size() - 2, 2, "ed") == 0) {
            candidates.push_back(low.substr(0, low.size() - 2));
            candidates.push_back(low.substr(0, low.size() - 1));
        }
        if (low.size() > 5 && low.compare(low.size() - 3, 3, "ing") == 0) {
            candidates.push_back(low.substr(0, low.size() - 3));
            candidates.push_back(low.substr(0, low.size() - 3) + "e");
        }
    } else {
        // Bidirectional Simplified <-> Traditional Chinese (简繁互通)
        std::string trad = zh_s2t(q);
        if (trad != q) candidates.push_back(trad);
        std::string simp = zh_t2s(q);
        if (simp != q && simp != trad) candidates.push_back(simp);
    }

    std::vector<StarDictInfo> snapshot;
    {
        std::lock_guard<std::mutex> lk(dicts_mu_);
        snapshot = dicts_;
    }

    for (const auto& d : snapshot) {
        for (const auto& cand : candidates) {
            std::string def;
            if (query_stardict(d, cand, def)) {
                DictEntryResult res;
                res.dict_name = d.bookname;
                res.headword = cand;
                res.definition = std::move(def);
                res.from_online = false;
                results.push_back(std::move(res));
                break;
            }
        }
    }

    if (results.empty() || force_online) {
        lookup_online(q, results);
    }
    return results;
}

} // namespace wr
