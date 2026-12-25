#include "hal/display.hpp"
#include "core/log.hpp"

#ifdef TARGET_KINDLE
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace wr {

namespace {

// Amazon Kindle i.MX6SL (Voyage, PW2, PW3, KOA1) mxcfb structures
struct mxcfb_rect {
    uint32_t top;
    uint32_t left;
    uint32_t width;
    uint32_t height;
};

struct mxcfb_alt_buffer_data {
    uint32_t phys_addr;
    uint32_t width;
    uint32_t height;
    struct mxcfb_rect alt_update_region;
};

// Classic 64-byte mxcfb_update_data (i.MX5 / early i.MX6)
struct mxcfb_update_data_v1 {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int hist_bw_waveform_mode;
    int hist_gray_waveform_mode;
    int temp;
    unsigned int flags;
    struct mxcfb_alt_buffer_data alt_buffer_data;
};

// Standard 64-byte NXP mxcfb_update_data (without hist_* fields)
struct mxcfb_update_data_std {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int temp;
    unsigned int flags;
    struct mxcfb_alt_buffer_data alt_buffer_data;
};

constexpr unsigned long MXCFB_SEND_UPDATE_V1  = _IOW('F', 0x2E, struct mxcfb_update_data_v1);
constexpr unsigned long MXCFB_SEND_UPDATE_STD = _IOW('F', 0x2E, struct mxcfb_update_data_std);
constexpr unsigned long MXCFB_WAIT_FOR_UPDATE_COMPLETE = _IOW('F', 0x2F, uint32_t);

constexpr uint32_t WAVEFORM_MODE_DU   = 1;
constexpr uint32_t WAVEFORM_MODE_GC16 = 2;
constexpr uint32_t WAVEFORM_MODE_GL16 = 3;
constexpr uint32_t WAVEFORM_MODE_AUTO = 257;

constexpr uint32_t UPDATE_MODE_PARTIAL = 0;
constexpr uint32_t UPDATE_MODE_FULL    = 1;
constexpr int TEMP_USE_AMBIENT         = 0x1000;

constexpr const char* VOYAGE_BL_PATH      = "/sys/class/backlight/max77696-bl/brightness";
constexpr const char* VOYAGE_BL_MAX_PATH  = "/sys/class/backlight/max77696-bl/max_brightness";
constexpr const char* FRONTLIGHT_PATH     = "/sys/devices/system/fl_tps6116x/fl_tps6116x0/fl_intensity";

int read_int_file(const char* path) {
    std::ifstream ifs(path);
    int v = -1;
    if (ifs >> v) return v;
    return -1;
}

} // namespace

class KindleDisplay : public Display {
public:
    ~KindleDisplay() override { shutdown(); }

    bool init() override {
        fb_fd_ = ::open("/dev/fb0", O_RDWR);
        if (fb_fd_ < 0) {
            log_error("KindleDisplay", std::string("Failed to open /dev/fb0: ") + std::strerror(errno));
            return false;
        }
        if (::ioctl(fb_fd_, FBIOGET_VSCREENINFO, &vinfo_) < 0 ||
            ::ioctl(fb_fd_, FBIOGET_FSCREENINFO, &finfo_) < 0) {
            log_error("KindleDisplay", "Failed to query fb screen info");
            shutdown();
            return false;
        }

        width_  = static_cast<int>(vinfo_.xres);
        height_ = static_cast<int>(vinfo_.yres);
        bpp_    = static_cast<int>(vinfo_.bits_per_pixel);
        stride_ = static_cast<int>(finfo_.line_length);
        fb_size_ = finfo_.smem_len;

        // Kindle Voyage grayscale polarity: grayscale==2 means inverted (0=white, 255=black)
        inverted_ = (vinfo_.grayscale == 2);

        fb_mem_ = static_cast<uint8_t*>(
            ::mmap(nullptr, fb_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd_, 0));
        if (fb_mem_ == MAP_FAILED) {
            fb_mem_ = nullptr;
            log_error("KindleDisplay", "Failed to mmap /dev/fb0");
            shutdown();
            return false;
        }

        log_info("KindleDisplay",
                 "Initialized /dev/fb0: " + std::to_string(width_) + "x" + std::to_string(height_) +
                 " bpp=" + std::to_string(bpp_) + " stride=" + std::to_string(stride_) +
                 " grayscale=" + std::to_string(vinfo_.grayscale));
        return true;
    }

    void shutdown() override {
        if (fb_mem_) {
            ::munmap(fb_mem_, fb_size_);
            fb_mem_ = nullptr;
        }
        if (fb_fd_ >= 0) {
            ::close(fb_fd_);
            fb_fd_ = -1;
        }
    }

    int width() const override { return width_; }
    int height() const override { return height_; }

    void present(const uint8_t* gray_buf, RefreshMode mode, const Rect* dirty) override {
        if (!fb_mem_ || !gray_buf) return;

        Rect r = dirty ? *dirty : Rect{0, 0, width_, height_};
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x + r.w > width_) r.w = width_ - r.x;
        if (r.y + r.h > height_) r.h = height_ - r.y;
        if (r.w <= 0 || r.h <= 0) return;

        // Blit 8-bit grayscale canvas into /dev/fb0 (respecting current yoffset)
        size_t y_base = static_cast<size_t>(vinfo_.yoffset) * stride_;
        for (int y = r.y; y < r.y + r.h; ++y) {
            const uint8_t* src = gray_buf + static_cast<size_t>(y) * width_ + r.x;
            uint8_t* dst = fb_mem_ + y_base + static_cast<size_t>(y) * stride_;
            if (bpp_ == 8) {
                uint8_t* d = dst + r.x;
                if (inverted_) {
                    for (int x = 0; x < r.w; ++x) d[x] = static_cast<uint8_t>(255 - src[x]);
                } else {
                    std::memcpy(d, src, static_cast<size_t>(r.w));
                }
            } else if (bpp_ == 32) {
                uint32_t* d = reinterpret_cast<uint32_t*>(dst) + r.x;
                for (int x = 0; x < r.w; ++x) {
                    uint8_t g = inverted_ ? static_cast<uint8_t>(255 - src[x]) : src[x];
                    d[x] = 0xFF000000u | (uint32_t(g) << 16) | (uint32_t(g) << 8) | g;
                }
            } else if (bpp_ == 16) {
                uint16_t* d = reinterpret_cast<uint16_t*>(dst) + r.x;
                for (int x = 0; x < r.w; ++x) {
                    uint8_t g = inverted_ ? static_cast<uint8_t>(255 - src[x]) : src[x];
                    d[x] = static_cast<uint16_t>(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
                }
            }
        }

        send_epdc_update(r, mode);
    }

    int get_frontlight() const override {
        int raw = read_int_file(VOYAGE_BL_PATH);
        if (raw >= 0) {
            int max_b = read_int_file(VOYAGE_BL_MAX_PATH);
            if (max_b <= 0) max_b = 255;
            return (raw * 24 + max_b / 2) / max_b;
        }
        return read_int_file(FRONTLIGHT_PATH);
    }

    bool set_frontlight(int level) override {
        if (level < 0) level = 0;
        if (level > 24) level = 24;
        int max_b = read_int_file(VOYAGE_BL_MAX_PATH);
        if (max_b > 0) {
            std::ofstream ofs(VOYAGE_BL_PATH);
            if (ofs.is_open()) {
                ofs << ((level * max_b + 12) / 24) << "\n";
                return ofs.good();
            }
        }
        std::ofstream ofs(FRONTLIGHT_PATH);
        if (!ofs.is_open()) return false;
        ofs << level << "\n";
        return ofs.good();
    }

    int get_battery_percent() const override {
        int pct = read_int_file("/sys/devices/system/wario_battery/wario_battery0/battery_capacity");
        if (pct >= 0) return pct;
        pct = read_int_file("/sys/devices/system/yoshi_battery/yoshi_battery0/battery_capacity");
        if (pct >= 0) return pct;
        pct = read_int_file("/sys/class/power_supply/max77696-battery/capacity");
        if (pct >= 0) return pct;
        return read_int_file("/sys/class/power_supply/bd7181x_bat/capacity");
    }

private:
    void send_epdc_update(const Rect& r, RefreshMode mode) {
        // Wait for any previous full-flash update to finish so EPDC never drops/blanks the next frame
        if (last_full_marker_ != 0) {
            uint32_t m = last_full_marker_;
            ::ioctl(fb_fd_, MXCFB_WAIT_FOR_UPDATE_COMPLETE, &m);
            last_full_marker_ = 0;
        }

        uint32_t wf = WAVEFORM_MODE_AUTO;
        uint32_t um = UPDATE_MODE_PARTIAL;
        switch (mode) {
            case RefreshMode::FastPartial:
                wf = WAVEFORM_MODE_AUTO;
                um = UPDATE_MODE_PARTIAL;
                break;
            case RefreshMode::QualityPartial:
                wf = WAVEFORM_MODE_AUTO;
                um = UPDATE_MODE_PARTIAL;
                break;
            case RefreshMode::FullFlash:
                wf = WAVEFORM_MODE_GC16;
                um = UPDATE_MODE_FULL;
                break;
        }

        uint32_t marker = ++marker_;
        if (um == UPDATE_MODE_FULL) {
            last_full_marker_ = marker;
        }

        auto try_v1 = [&]() -> bool {
            mxcfb_update_data_v1 u{};
            u.update_region = {static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.x),
                               static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h)};
            u.waveform_mode = wf;
            u.update_mode = um;
            u.update_marker = marker;
            u.hist_bw_waveform_mode = WAVEFORM_MODE_DU;
            u.hist_gray_waveform_mode = WAVEFORM_MODE_GC16;
            u.temp = TEMP_USE_AMBIENT;
            u.flags = 0;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_V1, &u) == 0;
        };

        auto try_std = [&]() -> bool {
            mxcfb_update_data_std u{};
            u.update_region = {static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.x),
                               static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h)};
            u.waveform_mode = wf;
            u.update_mode = um;
            u.update_marker = marker;
            u.temp = TEMP_USE_AMBIENT;
            u.flags = 0;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_STD, &u) == 0;
        };

        if (ioctl_variant_ == 0) {
            if (try_v1()) {
                ioctl_variant_ = 1;
                log_info("KindleDisplay", "Locked EPDC ioctl: Kindle i.MX6SL v1 (72-byte)");
            } else if (try_std()) {
                ioctl_variant_ = 2;
                log_info("KindleDisplay", "Locked EPDC ioctl: Standard mxcfb (64-byte)");
            } else {
                log_warn("KindleDisplay", std::string("EPDC ioctl failed: ") + std::strerror(errno));
            }
        } else if (ioctl_variant_ == 1) {
            try_v1();
        } else {
            try_std();
        }
    }

    int fb_fd_ = -1;
    fb_var_screeninfo vinfo_{};
    fb_fix_screeninfo finfo_{};
    uint8_t* fb_mem_ = nullptr;
    size_t fb_size_ = 0;
    int width_ = 1072;
    int height_ = 1448;
    int bpp_ = 8;
    int stride_ = 1072;
    bool inverted_ = false;
    uint32_t marker_ = 0;
    uint32_t last_full_marker_ = 0;
    int ioctl_variant_ = 0;
};

std::unique_ptr<Display> create_display() {
    return std::make_unique<KindleDisplay>();
}

} // namespace wr
#endif
