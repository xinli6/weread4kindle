#include "weread/crypto.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace wr {

namespace {

std::string to_hex(const uint8_t* data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::string to_upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

// ---------- MD5 (RFC 1321) ----------
inline uint32_t rotl32(uint32_t x, uint32_t n) { return (x << n) | (x >> (32 - n)); }

void md5_compute(const uint8_t* msg, size_t len, uint8_t digest[16]) {
    static const uint32_t s[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };

    size_t new_len = (((len + 8) / 64) + 1) * 64;
    std::vector<uint8_t> buf(new_len, 0);
    if (len > 0) std::memcpy(buf.data(), msg, len);
    buf[len] = 0x80;
    uint64_t bit_len = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) buf[new_len - 8 + i] = static_cast<uint8_t>((bit_len >> (8 * i)) & 0xFF);

    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    for (size_t offset = 0; offset < new_len; offset += 64) {
        uint32_t M[16];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = buf.data() + offset + i * 4;
            M[i] = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
        }
        uint32_t A = a0, B = b0, C = c0, D = d0;
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t F, g;
            if (i < 16)      { F = (B & C) | ((~B) & D); g = i; }
            else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) % 16; }
            else if (i < 48) { F = B ^ C ^ D;            g = (3 * i + 5) % 16; }
            else             { F = C ^ (B | (~D));       g = (7 * i) % 16; }
            F = F + A + K[i] + M[g];
            A = D; D = C; C = B;
            B = B + rotl32(F, s[i]);
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    uint32_t out[4] = {a0, b0, c0, d0};
    for (int i = 0; i < 4; ++i) {
        digest[i * 4 + 0] = static_cast<uint8_t>(out[i] & 0xFF);
        digest[i * 4 + 1] = static_cast<uint8_t>((out[i] >> 8) & 0xFF);
        digest[i * 4 + 2] = static_cast<uint8_t>((out[i] >> 16) & 0xFF);
        digest[i * 4 + 3] = static_cast<uint8_t>((out[i] >> 24) & 0xFF);
    }
}

// ---------- SHA-256 (FIPS 180-4) ----------
inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

void sha256_compute(const uint8_t* msg, size_t len, uint8_t digest[32]) {
    static const uint32_t K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };

    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };

    size_t new_len = (((len + 9) + 63) / 64) * 64;
    std::vector<uint8_t> buf(new_len, 0);
    if (len > 0) std::memcpy(buf.data(), msg, len);
    buf[len] = 0x80;
    uint64_t bit_len = static_cast<uint64_t>(len) * 8;
    for (int i = 0; i < 8; ++i) buf[new_len - 1 - i] = static_cast<uint8_t>((bit_len >> (8 * i)) & 0xFF);

    for (size_t offset = 0; offset < new_len; offset += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* p = buf.data() + offset + i * 4;
            w[i] = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;
            hh = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    for (int i = 0; i < 8; ++i) {
        digest[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xFF);
        digest[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFF);
        digest[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFF);
        digest[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFF);
    }
}

std::vector<size_t> weread_swap_positions(const std::string& encoded) {
    size_t length = encoded.size();
    if (length < 4) return {};
    if (length < 11) return {0, 2};

    size_t n = std::min<size_t>(4, (length + 9) / 10);
    std::string digits;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = static_cast<unsigned char>(encoded[length - 1 - i]);
        // Parse binary representation of ch as base-4 integer
        uint64_t val = 0;
        uint64_t pow4 = 1;
        unsigned int x = ch;
        while (x > 0) {
            if (x & 1u) val += pow4;
            pow4 *= 4;
            x >>= 1;
        }
        digits += std::to_string(val);
    }

    size_t m = length - n - 2;
    size_t step = std::to_string(m).size();
    std::vector<size_t> res;
    for (size_t i = 0; res.size() < 10 && i + step < digits.size(); i += step) {
        size_t v1 = std::stoull(digits.substr(i, step));
        size_t v2 = std::stoull(digits.substr(i + 1, step));
        res.push_back(v1 % m);
        res.push_back(v2 % m);
    }
    return res;
}

std::string weread_reverse_swaps(std::string s, const std::vector<size_t>& pos) {
    for (int i = static_cast<int>(pos.size()) - 1; i > 0; i -= 2) {
        for (size_t k : {size_t(1), size_t(0)}) {
            size_t left = pos[static_cast<size_t>(i)] + k;
            size_t right = pos[static_cast<size_t>(i - 1)] + k;
            if (left < s.size() && right < s.size()) {
                std::swap(s[left], s[right]);
            }
        }
    }
    return s;
}

} // namespace

std::string md5_hex(const std::string& data) {
    uint8_t d[16];
    md5_compute(reinterpret_cast<const uint8_t*>(data.data()), data.size(), d);
    return to_hex(d, 16);
}

std::string sha256_hex(const std::string& data) {
    uint8_t d[32];
    sha256_compute(reinterpret_cast<const uint8_t*>(data.data()), data.size(), d);
    return to_hex(d, 32);
}

std::string base64_encode(const std::string& in) {
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kB64[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kB64[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

std::string base64_decode(const std::string& in) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,62,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::string out;
    out.reserve((in.size() * 3) / 4);
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        int d = T[c];
        if (d == -1) continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::string weread_percent_encode(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string weread_sorted_query(const std::map<std::string, std::string>& params) {
    std::string out;
    bool first = true;
    for (const auto& kv : params) {
        if (!first) out.push_back('&');
        first = false;
        out += kv.first;
        out.push_back('=');
        out += weread_percent_encode(kv.second);
    }
    return out;
}

std::string weread_hash_id(const std::string& id) {
    if (id.empty()) return "";
    std::string h = md5_hex(id);
    std::string res = h.substr(0, 3);

    bool all_digits = true;
    for (unsigned char c : id) {
        if (!std::isdigit(c)) { all_digits = false; break; }
    }

    std::vector<std::string> chunks;
    char fa_type = all_digits ? '3' : '4';
    if (all_digits) {
        for (size_t i = 0; i < id.size(); i += 9) {
            uint64_t v = std::stoull(id.substr(i, 9));
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(v));
            chunks.emplace_back(buf);
        }
    } else {
        std::string hex_chars;
        for (unsigned char c : id) {
            char buf[4];
            std::snprintf(buf, sizeof(buf), "%x", c);
            hex_chars += buf;
        }
        chunks.push_back(std::move(hex_chars));
    }

    res.push_back(fa_type);
    res.push_back('2');
    res += h.substr(h.size() - 2);

    for (size_t i = 0; i < chunks.size(); ++i) {
        char len_hex[8];
        std::snprintf(len_hex, sizeof(len_hex), "%02x", static_cast<unsigned>(chunks[i].size()));
        res += len_hex;
        res += chunks[i];
        if (i + 1 < chunks.size()) res.push_back('g');
    }

    if (res.size() < 20) {
        res += h.substr(0, 20 - res.size());
    }
    res += md5_hex(res).substr(0, 3);
    return res;
}

std::string weread_cal_hash(const std::string& query) {
    int64_t a = 0x15051505;
    int64_t b = 0x15051505;
    int length = static_cast<int>(query.size());
    for (int i = length - 1; i > 0; i -= 2) {
        a = (a ^ (static_cast<int64_t>(static_cast<unsigned char>(query[i])) << ((length - i) % 30))) & 0x7FFFFFFF;
        b = (b ^ (static_cast<int64_t>(static_cast<unsigned char>(query[i - 1])) << (i % 30))) & 0x7FFFFFFF;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(a + b));
    return std::string(buf);
}

std::string weread_web_app_id(const std::string& user_agent) {
    std::string prefix;
    size_t pos = 0;
    int parts = 0;
    while (pos <= user_agent.size() && parts < 12) {
        size_t sp = user_agent.find(' ', pos);
        size_t len = (sp == std::string::npos) ? (user_agent.size() - pos) : (sp - pos);
        prefix += std::to_string(len % 10);
        ++parts;
        if (sp == std::string::npos) break;
        pos = sp + 1;
    }
    int64_t val = 0;
    for (unsigned char c : user_agent) {
        val = (0x83 * val + c) & 0x7FFFFFFF;
    }
    return "wb" + prefix + "h" + std::to_string(val);
}

std::string weread_sign_params(const std::map<std::string, std::string>& params) {
    return sha256_hex(weread_sorted_query(params));
}

std::string decode_weread_chapter(const std::vector<std::string>& parts) {
    std::string joined;
    for (const auto& shard : parts) {
        if (shard.size() <= 32) continue;
        std::string expected_md5 = shard.substr(0, 32);
        std::string body = shard.substr(32);
        if (to_upper(md5_hex(body)) == expected_md5) {
            joined += body;
        } else {
            // Fallback: if plain HTML/XML
            if (shard.find("<html") != std::string::npos || shard.find("<p") != std::string::npos) {
                return shard;
            }
            joined += body;
        }
    }
    if (joined.size() <= 1) return "";

    // Drop leading marker char, reverse positional swaps, and Base64 decode
    std::string body = joined.substr(1);
    std::string reordered = weread_reverse_swaps(body, weread_swap_positions(body));
    return base64_decode(reordered);
}

} // namespace wr
