#include "hal/display.hpp"
#include "core/log.hpp"

#ifndef TARGET_KINDLE
#include <cstdio>
#include <fstream>
#include <string>

namespace wr {

class SimDisplay : public Display {
public:
    bool init() override {
        log_info("SimDisplay", "Initialized 1072x1448 Kindle Voyage simulator (outputs build/sim_frame.pgm)");
        return true;
    }

    void shutdown() override {}

    int width() const override { return 1072; }
    int height() const override { return 1448; }

    void present(const uint8_t* gray_buf, RefreshMode mode, const Rect* dirty) override {
        (void)dirty;
        ++frame_count_;
        const char* mode_name = (mode == RefreshMode::FullFlash) ? "FULL"
                              : (mode == RefreshMode::FastPartial) ? "FAST_PARTIAL" : "QUALITY_PARTIAL";
        std::ofstream ofs("build/sim_frame.pgm", std::ios::binary);
        if (ofs.is_open()) {
            ofs << "P5\n" << width() << " " << height() << "\n255\n";
            ofs.write(reinterpret_cast<const char*>(gray_buf), static_cast<std::streamsize>(width() * height()));
        }
        log_debug("SimDisplay", "Frame #" + std::to_string(frame_count_) + " flushed (" + mode_name + ") -> build/sim_frame.pgm");
    }

    int get_frontlight() const override { return frontlight_; }
    bool set_frontlight(int level) override {
        if (level < 0) level = 0;
        if (level > 24) level = 24;
        frontlight_ = level;
        return true;
    }
    int get_battery_percent() const override { return 88; }

private:
    int frame_count_ = 0;
    int frontlight_ = 10;
};

std::unique_ptr<Display> create_display() {
    return std::make_unique<SimDisplay>();
}

} // namespace wr
#endif
