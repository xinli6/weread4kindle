#pragma once
#include <cstdint>
#include <vector>

namespace wr {

class Canvas {
public:
    Canvas(int width, int height);

    int width() const { return width_; }
    int height() const { return height_; }
    const uint8_t* data() const { return pixels_.data(); }
    uint8_t* data() { return pixels_.data(); }

    void clear(uint8_t gray = 255);
    void set_pixel(int x, int y, uint8_t gray);
    void blend_pixel(int x, int y, uint8_t fg_gray, uint8_t alpha);
    void fill_rect(int x, int y, int w, int h, uint8_t gray);
    void stroke_rect(int x, int y, int w, int h, int thickness, uint8_t gray);
    void draw_hline(int x, int y, int w, uint8_t gray);
    void draw_vline(int x, int y, int h, uint8_t gray);
    void blit_alpha(int x, int y, int w, int h, const uint8_t* alpha_buf, uint8_t fg_gray = 0);
    void blit_gray(int x, int y, int w, int h, const uint8_t* gray_buf);

private:
    int width_;
    int height_;
    std::vector<uint8_t> pixels_;
};

} // namespace wr
