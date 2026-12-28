#include "render/image.hpp"
#include <algorithm>
#include <cmath>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include "../third_party/stb_image.h"

namespace wr {

bool probe_image_size(const std::string& path, int& out_w, int& out_h) {
    int comp = 0;
    return stbi_info(path.c_str(), &out_w, &out_h, &comp) != 0 && out_w > 0 && out_h > 0;
}

bool is_transparent_spacer_image(const std::string& path) {
    int w = 0, h = 0, comp = 0;
    if (!stbi_info(path.c_str(), &w, &h, &comp) || w <= 0 || h <= 0) return false;
    // Fast exit: JPEGs and opaque 1/3-channel PNGs have no alpha channel
    if (comp != 2 && comp != 4) return false;

    unsigned char* raw = stbi_load(path.c_str(), &w, &h, &comp, 2);
    if (!raw) return false;
    const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
    size_t visible = 0;
    const size_t threshold = std::max<size_t>(1, total / 1000); // >0.1% visible pixels = real image
    for (size_t i = 0; i < total; ++i) {
        if (raw[i * 2 + 1] > 12) {
            if (++visible >= threshold) {
                stbi_image_free(raw);
                return false;
            }
        }
    }
    stbi_image_free(raw);
    return true;
}

bool load_eink_image(const std::string& path, int max_w, int max_h, GrayImage& out,
                     ImageFitMode fit, int rotate_deg, bool allow_upscale,
                     bool enhance_contrast) {
    int sw = 0, sh = 0, comp = 0;
    // Decode as 2-channel Gray+Alpha so transparent PNGs composite cleanly onto white (255)
    unsigned char* raw = stbi_load(path.c_str(), &sw, &sh, &comp, 2);
    if (!raw || sw <= 0 || sh <= 0) {
        if (raw) stbi_image_free(raw);
        return false;
    }

    // Normalize rotation to 0, 90, 180, 270
    int rot = ((rotate_deg % 360) + 360) % 360;
    bool swap_wh = (rot == 90 || rot == 270);
    int eff_sw = swap_wh ? sh : sw;
    int eff_sh = swap_wh ? sw : sh;

    // Pure integer fixed-point (8-bit frac) scaling & center-crop — 20x faster on softfp ARMv7!
    int dw = 1, dh = 1;
    int64_t src_x0_fp = 0, src_y0_fp = 0;
    int64_t step_x_fp = 256, step_y_fp = 256;

    if (fit == ImageFitMode::Cover) {
        dw = std::max(1, max_w);
        dh = std::max(1, max_h);
        // Pick smaller source-per-dest step so destination is filled completely
        int64_t sx_step = (static_cast<int64_t>(eff_sw) << 16) / dw;
        int64_t sy_step = (static_cast<int64_t>(eff_sh) << 16) / dh;
        int64_t step16 = std::min(sx_step, sy_step);
        step_x_fp = step16;
        step_y_fp = step16;
        int64_t used_w16 = step16 * dw;
        int64_t used_h16 = step16 * dh;
        src_x0_fp = ((static_cast<int64_t>(eff_sw) << 16) - used_w16) / 2;
        src_y0_fp = ((static_cast<int64_t>(eff_sh) << 16) - used_h16) / 2;
    } else if (fit == ImageFitMode::FitWidth) {
        double scale = static_cast<double>(max_w) / eff_sw;
        if (!allow_upscale && scale > 2.0) scale = 2.0;
        dw = std::max(1, static_cast<int>(std::round(eff_sw * scale)));
        dh = std::clamp(static_cast<int>(std::round(eff_sh * scale)), 1, 12000);
        step_x_fp = (static_cast<int64_t>(eff_sw) << 16) / dw;
        step_y_fp = (static_cast<int64_t>(eff_sh) << 16) / dh;
    } else {
        double scale = std::min(static_cast<double>(max_w) / eff_sw, static_cast<double>(max_h) / eff_sh);
        if (!allow_upscale && scale > 2.0) scale = 2.0;
        dw = std::max(1, static_cast<int>(std::round(eff_sw * scale)));
        dh = std::max(1, static_cast<int>(std::round(eff_sh * scale)));
        step_x_fp = (static_cast<int64_t>(eff_sw) << 16) / dw;
        step_y_fp = (static_cast<int64_t>(eff_sh) << 16) / dh;
    }

    auto sample_raw = [&](int ex, int ey) -> int {
        int rx = ex, ry = ey;
        if (rot == 90)       { rx = ey;            ry = sh - 1 - ex; }
        else if (rot == 180) { rx = sw - 1 - ex;   ry = sh - 1 - ey; }
        else if (rot == 270) { rx = sw - 1 - ey;   ry = ex; }
        rx = std::clamp(rx, 0, sw - 1);
        ry = std::clamp(ry, 0, sh - 1);
        size_t idx = (static_cast<size_t>(ry) * sw + rx) * 2;
        int g = raw[idx];
        int a = raw[idx + 1];
        if (a == 255) return g;
        return (g * a + 255 * (255 - a)) / 255;
    };

    std::vector<int16_t> buf(static_cast<size_t>(dw) * dh, 255);
    for (int y = 0; y < dh; ++y) {
        int64_t sy16 = src_y0_fp + y * step_y_fp + (step_y_fp >> 1) - 32768;
        int y0 = static_cast<int>(sy16 >> 16);
        int fy = static_cast<int>((sy16 >> 8) & 255);
        if (y0 < 0) { y0 = 0; fy = 0; }
        int y1 = y0 + 1;
        if (y0 >= eff_sh - 1) { y0 = eff_sh - 1; y1 = eff_sh - 1; fy = 0; }
        int ify = 256 - fy;

        int16_t* row_out = buf.data() + static_cast<size_t>(y) * dw;
        int64_t sx16 = src_x0_fp + (step_x_fp >> 1) - 32768;
        for (int x = 0; x < dw; ++x, sx16 += step_x_fp) {
            int x0 = static_cast<int>(sx16 >> 16);
            int fx = static_cast<int>((sx16 >> 8) & 255);
            if (x0 < 0) { x0 = 0; fx = 0; }
            int x1 = x0 + 1;
            if (x0 >= eff_sw - 1) { x0 = eff_sw - 1; x1 = eff_sw - 1; fx = 0; }
            int ifx = 256 - fx;

            int v00 = sample_raw(x0, y0);
            int v10 = sample_raw(x1, y0);
            int v01 = sample_raw(x0, y1);
            int v11 = sample_raw(x1, y1);
            int v0 = (v00 * ifx + v10 * fx) >> 8;
            int v1 = (v01 * ifx + v11 * fx) >> 8;
            row_out[x] = static_cast<int16_t>((v0 * ify + v1 * fy) >> 8);
        }
    }
    stbi_image_free(raw);

    // Optional high-contrast E-Ink enhancement: auto-level stretch (2%..97%) + crisp darkening S-curve + unsharp mask
    if (enhance_contrast && !buf.empty()) {
        int hist[256] = {};
        for (int16_t v : buf) hist[std::clamp(static_cast<int>(v), 0, 255)]++;
        int total = static_cast<int>(buf.size());
        int lo_target = total * 2 / 100;
        int hi_target = total * 97 / 100;
        int p_lo = 0, p_hi = 255, acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= lo_target) { p_lo = i; break; }
        }
        acc = 0;
        for (int i = 0; i < 256; ++i) {
            acc += hist[i];
            if (acc >= hi_target) { p_hi = i; break; }
        }
        int span = std::max(16, p_hi - p_lo);
        for (int16_t& v : buf) {
            int s = (std::clamp(static_cast<int>(v), p_lo, p_hi) - p_lo) * 255 / span;
            // Boost contrast & slightly darken midtones so faint lines/labels pop on E-Ink
            int c = ((s - 128) * 145) / 100 + 114;
            v = static_cast<int16_t>(std::clamp(c, 0, 255));
        }
    }

    // Subtle integer unsharp mask (strength 3/8 for covers, 1/2 for enhanced contrast) so lines/type stay crisp
    if ((fit == ImageFitMode::Cover || enhance_contrast) && dw >= 3 && dh >= 3) {
        int num = enhance_contrast ? 4 : 3;
        std::vector<int16_t> sharp = buf;
        for (int y = 1; y < dh - 1; ++y) {
            const int16_t* prev = buf.data() + static_cast<size_t>(y - 1) * dw;
            const int16_t* curr = buf.data() + static_cast<size_t>(y) * dw;
            const int16_t* next = buf.data() + static_cast<size_t>(y + 1) * dw;
            int16_t* dst = sharp.data() + static_cast<size_t>(y) * dw;
            for (int x = 1; x < dw - 1; ++x) {
                int blur = (prev[x] + next[x] + curr[x - 1] + curr[x + 1]) >> 2;
                int val = curr[x] + (((curr[x] - blur) * num) >> 3);
                dst[x] = static_cast<int16_t>(std::clamp(val, 0, 255));
            }
        }
        buf.swap(sharp);
    }

    // Fast pure-integer 16-level (4-bit) Floyd-Steinberg dithering for Kindle Voyage E-Ink Carta
    out.width = dw;
    out.height = dh;
    out.pixels.resize(static_cast<size_t>(dw) * dh);

    for (int y = 0; y < dh; ++y) {
        int16_t* row = buf.data() + static_cast<size_t>(y) * dw;
        int16_t* nrow = (y + 1 < dh) ? (row + dw) : nullptr;
        uint8_t* dst = out.pixels.data() + static_cast<size_t>(y) * dw;
        for (int x = 0; x < dw; ++x) {
            int old_val = std::clamp(static_cast<int>(row[x]), 0, 255);
            int q = ((old_val + 8) / 17) * 17;
            if (q > 255) q = 255;
            dst[x] = static_cast<uint8_t>(q);
            int err = old_val - q;
            if (x + 1 < dw)              row[x + 1]  = static_cast<int16_t>(row[x + 1]  + ((err * 7) >> 4));
            if (nrow) {
                if (x > 0)               nrow[x - 1] = static_cast<int16_t>(nrow[x - 1] + ((err * 3) >> 4));
                nrow[x]                              = static_cast<int16_t>(nrow[x]     + ((err * 5) >> 4));
                if (x + 1 < dw)          nrow[x + 1] = static_cast<int16_t>(nrow[x + 1] + (err >> 4));
            }
        }
    }
    return true;
}

} // namespace wr
