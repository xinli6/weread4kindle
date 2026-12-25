#pragma once
#include <cstdint>
#include <memory>
#include <string>

namespace wr {

enum class RefreshMode {
    FastPartial,   // DU / A2: ultra-fast partial refresh for page turns & menus
    QualityPartial,// GL16 / GC16 partial: crisp anti-aliased text without full flash
    FullFlash      // GC16 full: clears all ghosting
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

class Display {
public:
    virtual ~Display() = default;

    virtual bool init() = 0;
    virtual void shutdown() = 0;

    virtual int width() const = 0;
    virtual int height() const = 0;

    // Blit an 8-bit grayscale buffer (0=black, 255=white, size = width*height) and refresh E-Ink
    virtual void present(const uint8_t* gray_buf, RefreshMode mode, const Rect* dirty = nullptr) = 0;

    // Hardware helpers (Kindle Voyage frontlight & battery)
    virtual int get_frontlight() const { return -1; }
    virtual bool set_frontlight(int level) { (void)level; return false; }
    virtual int get_battery_percent() const { return -1; }
};

std::unique_ptr<Display> create_display();

} // namespace wr
