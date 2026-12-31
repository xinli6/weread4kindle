#include "hal/display.hpp"
#include "core/log.hpp"

#ifdef TARGET_KINDLE
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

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

// Classic 72-byte mxcfb_update_data (Kindle Voyage, PW2, PW3, KOA1)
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

// Kindle PW4 / KT4 (Rex) 80-byte mxcfb_update_data
struct mxcfb_update_data_rex {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int temp;
    unsigned int flags;
    int dither_mode;
    int quant_bit;
    struct mxcfb_alt_buffer_data alt_buffer_data;
    uint32_t hist_bw_waveform_mode;
    uint32_t hist_gray_waveform_mode;
};

// Kindle Oasis 2 / 3 (Zelda) 88-byte mxcfb_update_data
struct mxcfb_update_data_zelda {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int temp;
    unsigned int flags;
    int dither_mode;
    int quant_bit;
    struct mxcfb_alt_buffer_data alt_buffer_data;
    uint32_t hist_bw_waveform_mode;
    uint32_t hist_gray_waveform_mode;
    uint32_t ts_pxp;
    uint32_t ts_epdc;
};

// MediaTek (Kindle PW5, Kindle 2024 KT6, Scribe 2022) 96-byte hwtcon mxcfb_update_data_mtk
struct mxcfb_swipe_data {
    uint32_t direction;
    uint32_t steps;
};

struct mxcfb_update_data_mtk {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode;
    uint32_t update_mode;
    uint32_t update_marker;
    int temp;
    unsigned int flags;
    int dither_mode;
    int quant_bit;
    struct mxcfb_alt_buffer_data alt_buffer_data;
    struct mxcfb_swipe_data swipe_data;
    uint32_t hist_bw_waveform_mode;
    uint32_t hist_gray_waveform_mode;
    uint32_t ts_pxp;
    uint32_t ts_epdc;
};

struct mxcfb_update_marker_data {
    uint32_t update_marker;
    uint32_t collision_test;
};

constexpr unsigned long MXCFB_SEND_UPDATE_MTK   = _IOW('F', 0x2E, struct mxcfb_update_data_mtk);
constexpr unsigned long MXCFB_SEND_UPDATE_ZELDA = _IOW('F', 0x2E, struct mxcfb_update_data_zelda);
constexpr unsigned long MXCFB_SEND_UPDATE_REX   = _IOW('F', 0x2E, struct mxcfb_update_data_rex);
constexpr unsigned long MXCFB_SEND_UPDATE_V1    = _IOW('F', 0x2E, struct mxcfb_update_data_v1);
constexpr unsigned long MXCFB_SEND_UPDATE_STD   = _IOW('F', 0x2E, struct mxcfb_update_data_std);
constexpr unsigned long MXCFB_WAIT_FOR_UPDATE_COMPLETE_V1 = _IOW('F', 0x2F, uint32_t);
constexpr unsigned long MXCFB_WAIT_FOR_UPDATE_COMPLETE_V2 = _IOWR('F', 0x2F, struct mxcfb_update_marker_data);

constexpr uint32_t WAVEFORM_MODE_DU   = 1;
constexpr uint32_t WAVEFORM_MODE_GC16 = 2;
constexpr uint32_t WAVEFORM_MODE_GL16 = 3;
constexpr uint32_t WAVEFORM_MODE_AUTO = 257;

constexpr uint32_t UPDATE_MODE_PARTIAL = 0;
constexpr uint32_t UPDATE_MODE_FULL    = 1;
constexpr int TEMP_USE_AMBIENT         = 0x1000;
constexpr unsigned int EPDC_FLAG_ENABLE_INVERSION = 0x01;

int read_int_file(const char* path) {
    std::ifstream ifs(path);
    int v = -1;
    if (ifs >> v) return v;
    return -1;
}

int read_lipc_int(const char* prop) {
    std::string cmd = std::string("lipc-get-prop com.lab126.powerd ") + prop + " 2>/dev/null";
    FILE* fp = ::popen(cmd.c_str(), "r");
    if (!fp) return -1;
    char buf[64] = {};
    int val = -1;
    if (std::fgets(buf, sizeof(buf), fp)) {
        val = std::atoi(buf);
    }
    ::pclose(fp);
    return val;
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

        // Snapshot pre-launch Kindle Home framebuffer so shutdown() restores it cleanly
        size_t y_base = static_cast<size_t>(vinfo_.yoffset) * stride_;
        size_t visible_bytes = static_cast<size_t>(height_) * stride_;
        if (y_base + visible_bytes <= fb_size_) {
            saved_fb_.assign(fb_mem_ + y_base, fb_mem_ + y_base + visible_bytes);
        }

        log_info("KindleDisplay",
                 "Initialized /dev/fb0: " + std::to_string(width_) + "x" + std::to_string(height_) +
                 " bpp=" + std::to_string(bpp_) + " stride=" + std::to_string(stride_) +
                 " grayscale=" + std::to_string(vinfo_.grayscale));
        return true;
    }

    void shutdown() override {
        if (fb_mem_ && !saved_fb_.empty()) {
            size_t y_base = static_cast<size_t>(vinfo_.yoffset) * stride_;
            if (y_base + saved_fb_.size() <= fb_size_) {
                std::memcpy(fb_mem_ + y_base, saved_fb_.data(), saved_fb_.size());
                send_epdc_update(Rect{0, 0, width_, height_}, RefreshMode::FullFlash);
            }
            saved_fb_.clear();
        }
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

        // Wait for any previous full-flash update BEFORE touching fb_mem_ so EPDC never reads torn frames
        if (last_full_marker_ != 0) {
            wait_marker(last_full_marker_);
            last_full_marker_ = 0;
        }

        Rect r = dirty ? *dirty : Rect{0, 0, width_, height_};
        if (r.x < 0) { r.w += r.x; r.x = 0; }
        if (r.y < 0) { r.h += r.y; r.y = 0; }
        if (r.x + r.w > width_) r.w = width_ - r.x;
        if (r.y + r.h > height_) r.h = height_ - r.y;
        if (r.w <= 0 || r.h <= 0) return;

        auto blit_to_fb = [&](bool invert_polarity) {
            const bool eff_inv = inverted_ ^ invert_polarity;
            size_t y_base = static_cast<size_t>(vinfo_.yoffset) * stride_;
            for (int y = r.y; y < r.y + r.h; ++y) {
                const uint8_t* src = gray_buf + static_cast<size_t>(y) * width_ + r.x;
                uint8_t* dst = fb_mem_ + y_base + static_cast<size_t>(y) * stride_;
                if (bpp_ == 8) {
                    uint8_t* d = dst + r.x;
                    if (eff_inv) {
                        for (int x = 0; x < r.w; ++x) d[x] = static_cast<uint8_t>(255 - src[x]);
                    } else {
                        std::memcpy(d, src, static_cast<size_t>(r.w));
                    }
                } else if (bpp_ == 32) {
                    uint32_t* d = reinterpret_cast<uint32_t*>(dst) + r.x;
                    for (int x = 0; x < r.w; ++x) {
                        uint8_t g = eff_inv ? static_cast<uint8_t>(255 - src[x]) : src[x];
                        d[x] = 0xFF000000u | (uint32_t(g) << 16) | (uint32_t(g) << 8) | g;
                    }
                } else if (bpp_ == 16) {
                    uint16_t* d = reinterpret_cast<uint16_t*>(dst) + r.x;
                    for (int x = 0; x < r.w; ++x) {
                        uint8_t g = eff_inv ? static_cast<uint8_t>(255 - src[x]) : src[x];
                        d[x] = static_cast<uint16_t>(((g >> 3) << 11) | ((g >> 2) << 5) | (g >> 3));
                    }
                }
            }
        };

        // Write final gray_buf into /dev/fb0 ONCE (never mutating fb_mem_ mid-DMA -> zero tearing!).
        blit_to_fb(false);

        // On full-screen FullFlash, send a hardware-inverted DU polarity-clear pass using
        // EPDC_FLAG_ENABLE_INVERSION (reads the exact same fb_mem_!), wait for it to finish,
        // then send the crisp GC16 full render.
        if (mode == RefreshMode::FullFlash && r.w == width_ && r.h == height_) {
            auto t0 = std::chrono::steady_clock::now();
            uint32_t pre_marker = send_epdc_update(r, RefreshMode::FullFlash, WAVEFORM_MODE_DU,
                                                   EPDC_FLAG_ENABLE_INVERSION);
            if (pre_marker != 0) wait_marker(pre_marker);
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (elapsed_ms < 60) {
                ::usleep(180000);
            }
        }

        send_epdc_update(r, mode);
    }

    int get_frontlight() const override {
        // Fast direct sysfs probe across Voyage, PW5, Kindle 2024 (KT6), Scribe 2022, PW4
        struct BlPair { const char* val; const char* maxp; };
        static constexpr BlPair kBlPaths[] = {
            {"/sys/class/backlight/max77696-bl/brightness",   "/sys/class/backlight/max77696-bl/max_brightness"},
            {"/sys/class/backlight/bl/brightness",            "/sys/class/backlight/bl/max_brightness"},
            {"/sys/class/backlight/lm3630a_led/brightness",   "/sys/class/backlight/lm3630a_led/max_brightness"},
            {"/sys/class/backlight/lm3630a_ledb/brightness",  "/sys/class/backlight/lm3630a_ledb/max_brightness"},
            {"/sys/class/backlight/mxc_msp430.0/brightness",  "/sys/class/backlight/mxc_msp430.0/max_brightness"},
        };
        for (const auto& bp : kBlPaths) {
            int raw = read_int_file(bp.val);
            if (raw >= 0) {
                int max_b = read_int_file(bp.maxp);
                if (max_b <= 0) max_b = 255;
                return (raw * 24 + max_b / 2) / max_b;
            }
        }
        int legacy = read_int_file("/sys/devices/system/fl_tps6116x/fl_tps6116x0/fl_intensity");
        if (legacy >= 0) return legacy;
        return read_lipc_int("flIntensity");
    }

    bool set_frontlight(int level) override {
        if (level < 0) level = 0;
        if (level > 24) level = 24;

        // Prefer powerd lipc on MTK Kindles (syncs warm/cool LEDs cleanly), fallback to direct sysfs
        struct BlPair { const char* val; const char* maxp; };
        static constexpr BlPair kBlPaths[] = {
            {"/sys/class/backlight/max77696-bl/brightness",   "/sys/class/backlight/max77696-bl/max_brightness"},
            {"/sys/class/backlight/bl/brightness",            "/sys/class/backlight/bl/max_brightness"},
            {"/sys/class/backlight/lm3630a_led/brightness",   "/sys/class/backlight/lm3630a_led/max_brightness"},
            {"/sys/class/backlight/lm3630a_ledb/brightness",  "/sys/class/backlight/lm3630a_ledb/max_brightness"},
        };
        for (const auto& bp : kBlPaths) {
            int max_b = read_int_file(bp.maxp);
            if (max_b > 0) {
                std::ofstream ofs(bp.val);
                if (ofs.is_open()) {
                    ofs << ((level * max_b + 12) / 24) << "\n";
                    if (ofs.good()) return true;
                }
            }
        }
        {
            std::ofstream ofs("/sys/devices/system/fl_tps6116x/fl_tps6116x0/fl_intensity");
            if (ofs.is_open()) {
                ofs << level << "\n";
                if (ofs.good()) return true;
            }
        }
        std::string cmd = "lipc-set-prop com.lab126.powerd flIntensity " + std::to_string(level) + " 2>/dev/null";
        return ::system(cmd.c_str()) == 0;
    }

    int get_battery_percent() const override {
        static constexpr const char* kBatPaths[] = {
            "/sys/devices/system/wario_battery/wario_battery0/battery_capacity",
            "/sys/devices/system/yoshi_battery/yoshi_battery0/battery_capacity",
            "/sys/class/power_supply/bd71827_bat/capacity",
            "/sys/class/power_supply/bd7181x_bat/capacity",
            "/sys/class/power_supply/max77796-battery/capacity",
            "/sys/class/power_supply/max77696-battery/capacity",
            "/sys/class/power_supply/battery/capacity",
        };
        for (const char* p : kBatPaths) {
            int pct = read_int_file(p);
            if (pct >= 0) return pct;
        }
        return read_lipc_int("battLevel");
    }

private:
    void wait_marker(uint32_t marker) {
        if (marker == 0) return;
        mxcfb_update_marker_data md{marker, 0};
        if (::ioctl(fb_fd_, MXCFB_WAIT_FOR_UPDATE_COMPLETE_V2, &md) == 0) return;
        ::ioctl(fb_fd_, MXCFB_WAIT_FOR_UPDATE_COMPLETE_V1, &marker);
    }

    uint32_t send_epdc_update(const Rect& r, RefreshMode mode,
                              uint32_t override_wf = 0, unsigned int flags = 0) {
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
        if (override_wf != 0) wf = override_wf;

        uint32_t marker = ++marker_;
        if (um == UPDATE_MODE_FULL && flags == 0) {
            last_full_marker_ = marker;
        }

        auto try_mtk = [&]() -> bool {
            mxcfb_update_data_mtk u{};
            u.update_region = {static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.x),
                               static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h)};
            u.waveform_mode = wf;
            u.update_mode = um;
            u.update_marker = marker;
            u.temp = TEMP_USE_AMBIENT;
            u.flags = flags;
            u.hist_bw_waveform_mode = WAVEFORM_MODE_DU;
            u.hist_gray_waveform_mode = WAVEFORM_MODE_GC16;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_MTK, &u) == 0;
        };

        auto try_zelda = [&]() -> bool {
            mxcfb_update_data_zelda u{};
            u.update_region = {static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.x),
                               static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h)};
            u.waveform_mode = wf;
            u.update_mode = um;
            u.update_marker = marker;
            u.temp = TEMP_USE_AMBIENT;
            u.flags = flags;
            u.hist_bw_waveform_mode = WAVEFORM_MODE_DU;
            u.hist_gray_waveform_mode = WAVEFORM_MODE_GC16;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_ZELDA, &u) == 0;
        };

        auto try_rex = [&]() -> bool {
            mxcfb_update_data_rex u{};
            u.update_region = {static_cast<uint32_t>(r.y), static_cast<uint32_t>(r.x),
                               static_cast<uint32_t>(r.w), static_cast<uint32_t>(r.h)};
            u.waveform_mode = wf;
            u.update_mode = um;
            u.update_marker = marker;
            u.temp = TEMP_USE_AMBIENT;
            u.flags = flags;
            u.hist_bw_waveform_mode = WAVEFORM_MODE_DU;
            u.hist_gray_waveform_mode = WAVEFORM_MODE_GC16;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_REX, &u) == 0;
        };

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
            u.flags = flags;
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
            u.flags = flags;
            return ::ioctl(fb_fd_, MXCFB_SEND_UPDATE_STD, &u) == 0;
        };

        if (ioctl_variant_ == 0) {
            if (try_mtk()) {
                ioctl_variant_ = 5;
                log_info("KindleDisplay", "Locked EPDC ioctl: Kindle MTK hwtcon (96-byte)");
            } else if (try_zelda()) {
                ioctl_variant_ = 4;
                log_info("KindleDisplay", "Locked EPDC ioctl: Kindle Zelda/Oasis (88-byte)");
            } else if (try_rex()) {
                ioctl_variant_ = 3;
                log_info("KindleDisplay", "Locked EPDC ioctl: Kindle Rex/PW4 (80-byte)");
            } else if (try_v1()) {
                ioctl_variant_ = 1;
                log_info("KindleDisplay", "Locked EPDC ioctl: Kindle i.MX6SL v1 (72-byte)");
            } else if (try_std()) {
                ioctl_variant_ = 2;
                log_info("KindleDisplay", "Locked EPDC ioctl: Standard mxcfb (64-byte)");
            } else {
                log_warn("KindleDisplay", std::string("EPDC ioctl failed: ") + std::strerror(errno));
            }
        } else if (ioctl_variant_ == 5) {
            try_mtk();
        } else if (ioctl_variant_ == 4) {
            try_zelda();
        } else if (ioctl_variant_ == 3) {
            try_rex();
        } else if (ioctl_variant_ == 1) {
            try_v1();
        } else {
            try_std();
        }
        return marker;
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
    std::vector<uint8_t> saved_fb_;
};

std::unique_ptr<Display> create_display() {
    return std::make_unique<KindleDisplay>();
}

} // namespace wr
#endif
