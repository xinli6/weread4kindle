#include "render/qrcode.hpp"
#include <algorithm>
#include <array>
#include <cstddef>

namespace wr {

namespace {

// Version 1..10 parameters for ECC Level L
struct VersionInfo {
    int version;
    int total_codewords;
    int ecc_per_block;
    int num_blocks;
};

constexpr VersionInfo kVersionsL[] = {
    { 1,  26,  7, 1}, // max 17 bytes
    { 2,  44, 10, 1}, // max 32 bytes
    { 3,  70, 15, 1}, // max 53 bytes
    { 4, 100, 20, 1}, // max 78 bytes
    { 5, 134, 26, 1}, // max 106 bytes
    { 6, 172, 18, 2}, // max 134 bytes
    { 7, 196, 20, 2}, // max 154 bytes
    { 8, 242, 24, 2}, // max 192 bytes
    { 9, 292, 30, 2}, // max 230 bytes
    {10, 346, 18, 4}, // max 271 bytes (2 short + 2 long blocks)
};

// Alignment pattern center coordinates for versions 2..10
std::vector<int> alignment_positions(int ver) {
    switch (ver) {
        case 1: return {};
        case 2: return {6, 18};
        case 3: return {6, 22};
        case 4: return {6, 26};
        case 5: return {6, 30};
        case 6: return {6, 34};
        case 7: return {6, 22, 38};
        case 8: return {6, 24, 42};
        case 9: return {6, 26, 46};
        case 10: return {6, 28, 50};
        default: return {};
    }
}

uint8_t gf_mul(uint8_t x, uint8_t y) {
    uint8_t z = 0;
    for (int i = 7; i >= 0; --i) {
        z = static_cast<uint8_t>((z << 1) ^ ((z >> 7) * 0x1D));
        z ^= static_cast<uint8_t>(((y >> i) & 1) * x);
    }
    return z;
}

std::vector<uint8_t> rs_generator(int degree) {
    std::vector<uint8_t> result(static_cast<size_t>(degree), 0);
    result.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            result[j] = gf_mul(result[j], root);
            if (j + 1 < degree) result[j] ^= result[j + 1];
        }
        root = gf_mul(root, 0x02);
    }
    return result;
}

std::vector<uint8_t> rs_remainder(const std::vector<uint8_t>& data, const std::vector<uint8_t>& gen) {
    std::vector<uint8_t> rem(gen.size(), 0);
    for (uint8_t b : data) {
        uint8_t factor = b ^ rem[0];
        rem.erase(rem.begin());
        rem.push_back(0);
        for (size_t i = 0; i < gen.size(); ++i) {
            rem[i] ^= gf_mul(gen[i], factor);
        }
    }
    return rem;
}

void append_bits(std::vector<uint8_t>& bits, uint32_t val, int len) {
    for (int i = len - 1; i >= 0; --i) {
        bits.push_back(static_cast<uint8_t>((val >> i) & 1));
    }
}

uint32_t format_bits_L(int mask) {
    // ECC Level L = 01
    uint32_t data = (1u << 3) | static_cast<uint32_t>(mask);
    uint32_t rem = data;
    for (int i = 0; i < 10; ++i) {
        rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
    }
    return ((data << 10) | rem) ^ 0x5412u;
}

uint32_t version_bits(int ver) {
    uint32_t rem = static_cast<uint32_t>(ver);
    for (int i = 0; i < 12; ++i) {
        rem = (rem << 1) ^ ((rem >> 11) * 0x1F25u);
    }
    return (static_cast<uint32_t>(ver) << 12) | rem;
}

} // namespace

bool QrCode::encode_text(const std::string& text, QrCode& out) {
    const size_t n = text.size();
    const VersionInfo* chosen = nullptr;
    for (const auto& vi : kVersionsL) {
        int data_cw = vi.total_codewords - vi.ecc_per_block * vi.num_blocks;
        int char_count_bits = (vi.version <= 9) ? 8 : 16;
        int needed_bits = 4 + char_count_bits + static_cast<int>(n) * 8;
        if (needed_bits <= data_cw * 8) {
            chosen = &vi;
            break;
        }
    }
    if (!chosen) return false;

    const int ver = chosen->version;
    const int sz = ver * 4 + 17;
    const int data_cw = chosen->total_codewords - chosen->ecc_per_block * chosen->num_blocks;

    // 1. Encode byte segment
    std::vector<uint8_t> bits;
    append_bits(bits, 0b0100, 4); // Byte mode
    append_bits(bits, static_cast<uint32_t>(n), ver <= 9 ? 8 : 16);
    for (unsigned char c : text) append_bits(bits, c, 8);

    // Terminator + byte alignment
    int cap_bits = data_cw * 8;
    int term = std::min(4, cap_bits - static_cast<int>(bits.size()));
    append_bits(bits, 0, term);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> data_bytes;
    data_bytes.reserve(static_cast<size_t>(data_cw));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int j = 0; j < 8; ++j) b = static_cast<uint8_t>((b << 1) | bits[i + j]);
        data_bytes.push_back(b);
    }
    uint8_t pad[2] = {0xEC, 0x11};
    int pi = 0;
    while (static_cast<int>(data_bytes.size()) < data_cw) {
        data_bytes.push_back(pad[pi++ & 1]);
    }

    // 2. Split into blocks & compute RS ECC
    int num_blocks = chosen->num_blocks;
    int num_long = data_cw % num_blocks;
    int short_len = data_cw / num_blocks;
    int num_short = num_blocks - num_long;
    auto gen = rs_generator(chosen->ecc_per_block);

    std::vector<std::vector<uint8_t>> blocks(static_cast<size_t>(num_blocks));
    std::vector<std::vector<uint8_t>> eccs(static_cast<size_t>(num_blocks));
    size_t offset = 0;
    for (int i = 0; i < num_blocks; ++i) {
        int len = short_len + (i >= num_short ? 1 : 0);
        blocks[i].assign(data_bytes.begin() + static_cast<ptrdiff_t>(offset),
                         data_bytes.begin() + static_cast<ptrdiff_t>(offset + len));
        offset += static_cast<size_t>(len);
        eccs[i] = rs_remainder(blocks[i], gen);
    }

    // Interleave data and ECC codewords
    std::vector<uint8_t> final_cw;
    final_cw.reserve(static_cast<size_t>(chosen->total_codewords));
    for (int i = 0; i < short_len + (num_long > 0 ? 1 : 0); ++i) {
        for (int b = 0; b < num_blocks; ++b) {
            if (i < static_cast<int>(blocks[b].size())) final_cw.push_back(blocks[b][i]);
        }
    }
    for (int i = 0; i < chosen->ecc_per_block; ++i) {
        for (int b = 0; b < num_blocks; ++b) {
            final_cw.push_back(eccs[b][i]);
        }
    }

    // 3. Place function patterns
    std::vector<uint8_t> mod(static_cast<size_t>(sz * sz), 0);
    std::vector<uint8_t> is_func(static_cast<size_t>(sz * sz), 0);

    auto set_func = [&](int x, int y, bool dark) {
        if (x < 0 || x >= sz || y < 0 || y >= sz) return;
        mod[static_cast<size_t>(y * sz + x)] = dark ? 1 : 0;
        is_func[static_cast<size_t>(y * sz + x)] = 1;
    };

    // Timing patterns
    for (int i = 0; i < sz; ++i) {
        set_func(6, i, (i % 2) == 0);
        set_func(i, 6, (i % 2) == 0);
    }

    // Finder patterns + separators
    auto draw_finder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; ++dy) {
            for (int dx = -4; dx <= 4; ++dx) {
                int d = std::max(std::abs(dx), std::abs(dy));
                bool dark = (d != 2 && d != 4);
                set_func(cx + dx, cy + dy, dark);
            }
        }
    };
    draw_finder(3, 3);
    draw_finder(sz - 4, 3);
    draw_finder(3, sz - 4);

    // Alignment patterns
    auto apos = alignment_positions(ver);
    for (size_t i = 0; i < apos.size(); ++i) {
        for (size_t j = 0; j < apos.size(); ++j) {
            if ((i == 0 && j == 0) || (i == 0 && j + 1 == apos.size()) || (i + 1 == apos.size() && j == 0))
                continue;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    int d = std::max(std::abs(dx), std::abs(dy));
                    set_func(apos[i] + dx, apos[j] + dy, d != 1);
                }
            }
        }
    }

    // Reserve format areas + dark module
    auto draw_format = [&](int mask) {
        uint32_t fb = format_bits_L(mask);
        for (int i = 0; i <= 5; ++i) set_func(8, i, ((fb >> i) & 1) != 0);
        set_func(8, 7, ((fb >> 6) & 1) != 0);
        set_func(8, 8, ((fb >> 7) & 1) != 0);
        set_func(7, 8, ((fb >> 8) & 1) != 0);
        for (int i = 9; i < 15; ++i) set_func(14 - i, 8, ((fb >> i) & 1) != 0);

        for (int i = 0; i < 8; ++i) set_func(sz - 1 - i, 8, ((fb >> i) & 1) != 0);
        for (int i = 8; i < 15; ++i) set_func(8, sz - 15 + i, ((fb >> i) & 1) != 0);
        set_func(8, sz - 8, true);
    };
    draw_format(0);

    // Version info for ver >= 7
    if (ver >= 7) {
        uint32_t vb = version_bits(ver);
        for (int i = 0; i < 18; ++i) {
            bool dark = ((vb >> i) & 1) != 0;
            int a = sz - 11 + (i % 3);
            int b = i / 3;
            set_func(a, b, dark);
            set_func(b, a, dark);
        }
    }

    // 4. Place data bits in zig-zag
    size_t bit_idx = 0;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < sz; ++vert) {
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                bool upward = (((right + 1) & 2) == 0);
                int y = upward ? (sz - 1 - vert) : vert;
                if (!is_func[static_cast<size_t>(y * sz + x)] && bit_idx < final_cw.size() * 8) {
                    bool dark = ((final_cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1) != 0;
                    mod[static_cast<size_t>(y * sz + x)] = dark ? 1 : 0;
                    ++bit_idx;
                }
            }
        }
    }

    // 5. Apply mask 0 ((x + y) % 2 == 0) — simple, reliable, scannable by all WeChat scanners
    constexpr int kMask = 0;
    for (int y = 0; y < sz; ++y) {
        for (int x = 0; x < sz; ++x) {
            if (!is_func[static_cast<size_t>(y * sz + x)] && ((x + y) % 2 == 0)) {
                mod[static_cast<size_t>(y * sz + x)] ^= 1;
            }
        }
    }
    draw_format(kMask);

    out.size_ = sz;
    out.modules_ = std::move(mod);
    return true;
}

void QrCode::draw(Canvas& canvas, int center_x, int center_y, int target_px) const {
    if (size_ <= 0) return;
    const int quiet = 4;
    const int total_mods = size_ + quiet * 2;
    const int scale = std::max(1, target_px / total_mods);
    const int draw_px = total_mods * scale;
    const int ox = center_x - draw_px / 2;
    const int oy = center_y - draw_px / 2;

    canvas.fill_rect(ox, oy, draw_px, draw_px, 255);
    for (int y = 0; y < size_; ++y) {
        for (int x = 0; x < size_; ++x) {
            if (module(x, y)) {
                canvas.fill_rect(ox + (x + quiet) * scale, oy + (y + quiet) * scale, scale, scale, 0);
            }
        }
    }
}

} // namespace wr
