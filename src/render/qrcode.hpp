#pragma once
#include "render/canvas.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace wr {

// ISO/IEC 18004 QR Code (Byte mode, ECC Level L, Versions 1..10, up to 271 bytes)
class QrCode {
public:
    static bool encode_text(const std::string& text, QrCode& out);

    int size() const { return size_; }
    bool module(int x, int y) const {
        if (x < 0 || x >= size_ || y < 0 || y >= size_) return false;
        return modules_[static_cast<size_t>(y) * size_ + x] != 0;
    }

    // Draw centered QR code with quiet zone onto an 8-bit grayscale Canvas
    void draw(Canvas& canvas, int center_x, int center_y, int target_px) const;

private:
    int size_ = 0;
    std::vector<uint8_t> modules_;
};

} // namespace wr
