#include "render/canvas.hpp"
#include <algorithm>
#include <cstring>

namespace wr {

Canvas::Canvas(int width, int height)
    : width_(width), height_(height), pixels_(static_cast<size_t>(width) * height, 255) {}

void Canvas::clear(uint8_t gray) {
    std::memset(pixels_.data(), gray, pixels_.size());
}

void Canvas::set_pixel(int x, int y, uint8_t gray) {
    if (x < 0 || x >= width_ || y < 0 || y >= height_) return;
    pixels_[static_cast<size_t>(y) * width_ + x] = gray;
}

void Canvas::blend_pixel(int x, int y, uint8_t fg_gray, uint8_t alpha) {
    if (alpha == 0 || x < 0 || x >= width_ || y < 0 || y >= height_) return;
    uint8_t& dst = pixels_[static_cast<size_t>(y) * width_ + x];
    if (alpha == 255) {
        dst = fg_gray;
        return;
    }
    uint32_t inv = 255 - alpha;
    dst = static_cast<uint8_t>((fg_gray * alpha + dst * inv + 127) / 255);
}

void Canvas::fill_rect(int x, int y, int w, int h, uint8_t gray) {
    int x0 = std::max(0, x);
    int y0 = std::max(0, y);
    int x1 = std::min(width_, x + w);
    int y1 = std::min(height_, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    for (int py = y0; py < y1; ++py) {
        std::memset(pixels_.data() + static_cast<size_t>(py) * width_ + x0, gray, static_cast<size_t>(x1 - x0));
    }
}

void Canvas::stroke_rect(int x, int y, int w, int h, int thickness, uint8_t gray) {
    fill_rect(x, y, w, thickness, gray);
    fill_rect(x, y + h - thickness, w, thickness, gray);
    fill_rect(x, y, thickness, h, gray);
    fill_rect(x + w - thickness, y, thickness, h, gray);
}

void Canvas::draw_hline(int x, int y, int w, uint8_t gray) {
    fill_rect(x, y, w, 1, gray);
}

void Canvas::draw_vline(int x, int y, int h, uint8_t gray) {
    fill_rect(x, y, 1, h, gray);
}

void Canvas::blit_alpha(int x, int y, int w, int h, const uint8_t* alpha_buf, uint8_t fg_gray) {
    if (!alpha_buf || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; ++row) {
        int dy = y + row;
        if (dy < 0 || dy >= height_) continue;
        const uint8_t* src = alpha_buf + static_cast<size_t>(row) * w;
        for (int col = 0; col < w; ++col) {
            uint8_t a = src[col];
            if (a > 0) blend_pixel(x + col, dy, fg_gray, a);
        }
    }
}

void Canvas::blit_gray(int x, int y, int w, int h, const uint8_t* gray_buf) {
    if (!gray_buf || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; ++row) {
        int dy = y + row;
        if (dy < 0 || dy >= height_) continue;
        int sx0 = (x < 0) ? -x : 0;
        int dx0 = (x < 0) ? 0 : x;
        int copy_w = std::min(w - sx0, width_ - dx0);
        if (copy_w <= 0) continue;
        std::memcpy(pixels_.data() + static_cast<size_t>(dy) * width_ + dx0,
                    gray_buf + static_cast<size_t>(row) * w + sx0,
                    static_cast<size_t>(copy_w));
    }
}

} // namespace wr
