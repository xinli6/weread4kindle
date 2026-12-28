#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wr {

struct GrayImage {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels; // 8-bit grayscale (0=black, 255=white)
};

enum class ImageFitMode {
    Contain,  // Preserve entire image within (max_w, max_h), no cropping (default for illustrations)
    Cover,    // Fill (max_w, max_h) edge-to-edge with center crop, no white borders (for covers/lockscreen)
    FitWidth  // Scale to full max_w width, preserving aspect ratio (height may exceed max_h for tall images)
};

// Decode JPEG/PNG/GIF/BMP file, scale according to fit mode, optionally rotate (0/90/180/270 deg),
// and apply fast integer 16-level E-Ink Floyd-Steinberg dithering.
bool load_eink_image(const std::string& path, int max_w, int max_h, GrayImage& out,
                     ImageFitMode fit = ImageFitMode::Contain,
                     int rotate_deg = 0, bool allow_upscale = false,
                     bool enhance_contrast = false);

// Fast probe image dimensions without decoding full pixels.
bool probe_image_size(const std::string& path, int& out_w, int& out_h);

// Returns true if the image has an alpha channel and is completely (or >99.9%) transparent
// (e.g. publisher CSS bleed-pic spacer PNGs). Returns false immediately for opaque JPEGs/PNGs.
bool is_transparent_spacer_image(const std::string& path);

} // namespace wr
