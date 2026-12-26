#include "hal/input.hpp"
#include "core/log.hpp"

#ifdef TARGET_KINDLE
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace wr {

namespace {

constexpr int VOYAGE_KEY_PAGEUP   = 104; // KEY_PAGEUP (fsr_keypad)
constexpr int VOYAGE_KEY_PAGEDOWN = 109; // KEY_PAGEDOWN (fsr_keypad)
constexpr int OASIS_KEY_NEXT      = 191; // KEY_F21 (Kindle Oasis / legacy)
constexpr int OASIS_KEY_PREV      = 193; // KEY_F23 (Kindle Oasis / legacy)
constexpr int VOYAGE_KEY_POWER    = 116; // KEY_POWER

// Kindle Voyage edge cold spots next to PagePress bezels (prevents accidental edge touch when squeezing)
bool is_voyage_cold_spot(int x, int y) {
    struct Spot { int cx, cy, r; };
    static constexpr Spot kSpots[4] = {
        {1130, 485, 80}, {1150, 910, 120},
        {-50,  485, 80}, {-70,  910, 120}
    };
    for (const auto& s : kSpots) {
        int dx = x - s.cx;
        int dy = y - s.cy;
        if (dx * dx + dy * dy < s.r * s.r) return true;
    }
    return false;
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct DeviceNode {
    int fd = -1;
    std::string name;
    bool is_touch = false;
    bool is_pagepress = false;
    bool grabbed = false;
    int min_x = 0, max_x = 1072;
    int min_y = 0, max_y = 1448;
};

} // namespace

class KindleInput : public Input {
public:
    ~KindleInput() override { shutdown(); }

    bool init(int screen_w, int screen_h) override {
        screen_w_ = screen_w;
        screen_h_ = screen_h;

        for (int i = 0; i < 16; ++i) {
            std::string path = "/dev/input/event" + std::to_string(i);
            int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;

            char name[128] = {};
            ::ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            std::string dev_name(name);
            std::string low_name = dev_name;
            for (char& c : low_name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            // Skip Scribe Wacom/EMR stylus digitizer nodes so finger touch isn't confused with pen hover
            if (low_name.find("wacom") != std::string::npos ||
                low_name.find("stylus") != std::string::npos ||
                low_name.find("digitizer") != std::string::npos ||
                low_name.find("pen") != std::string::npos) {
                ::close(fd);
                continue;
            }

            DeviceNode node;
            node.fd = fd;
            node.name = dev_name;

            if (low_name.find("fsr") != std::string::npos) {
                node.is_pagepress = true;
                has_voyage_fsr_ = true;
            } else if (low_name.find("keypad") != std::string::npos ||
                       low_name.find("gpio-keys") != std::string::npos ||
                       low_name.find("mtk-kpd") != std::string::npos ||
                       low_name.find("pmic") != std::string::npos ||
                       low_name.find("pwr") != std::string::npos ||
                       low_name.find("power") != std::string::npos ||
                       low_name.find("bd718") != std::string::npos ||
                       low_name.find("max77") != std::string::npos) {
                node.is_pagepress = true;
            }

            input_absinfo abs_x{}, abs_y{};
            if (::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0 &&
                ::ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0 &&
                abs_x.maximum > 0 && abs_y.maximum > 0) {
                node.is_touch = true;
                node.min_x = abs_x.minimum;
                node.max_x = abs_x.maximum;
                node.min_y = abs_y.minimum;
                node.max_y = abs_y.maximum;
            } else if (::ioctl(fd, EVIOCGABS(ABS_X), &abs_x) == 0 &&
                       ::ioctl(fd, EVIOCGABS(ABS_Y), &abs_y) == 0 &&
                       abs_x.maximum > 0 && abs_y.maximum > 0) {
                node.is_touch = true;
                node.min_x = abs_x.minimum;
                node.max_x = abs_x.maximum;
                node.min_y = abs_y.minimum;
                node.max_y = abs_y.maximum;
            }

            if (node.is_touch || node.is_pagepress) {
                // Exclusively grab touch/PagePress devices in the Linux kernel so Amazon UI/Xorg
                // can NEVER receive touch-through taps while WeRead4Kindle is active.
                if (::ioctl(fd, EVIOCGRAB, 1) == 0) {
                    node.grabbed = true;
                }
                log_info("KindleInput", "Opened " + path + " (" + dev_name + ")" +
                         (node.is_touch ? " [TOUCH]" : "") +
                         (node.is_pagepress ? " [KEYS/PAGEPRESS]" : "") +
                         (node.grabbed ? " [GRABBED]" : ""));
                devices_.push_back(node);
            } else {
                ::close(fd);
            }
        }
        return !devices_.empty();
    }

    void shutdown() override {
        for (auto& d : devices_) {
            if (d.fd >= 0) {
                if (d.grabbed) ::ioctl(d.fd, EVIOCGRAB, 0);
                ::close(d.fd);
            }
        }
        devices_.clear();
    }

    InputEvent poll(int timeout_ms) override {
        if (devices_.empty()) {
            ::usleep(static_cast<useconds_t>(timeout_ms * 1000));
            return {};
        }

        std::vector<pollfd> pfds;
        pfds.reserve(devices_.size());
        for (const auto& d : devices_) {
            pfds.push_back({d.fd, POLLIN, 0});
        }

        int eff_timeout = timeout_ms;
        if (touch_active_ && touch_started_ && !long_press_active_ && !moved_too_far_) {
            eff_timeout = std::min(timeout_ms, 45);
        }

        int ret = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), eff_timeout);
        if (ret < 0) return {};

        if (ret == 0) {
            if (touch_active_ && touch_started_ && !long_press_active_ && !moved_too_far_) {
                if (now_ms() - touch_down_ms_ >= 360) {
                    if (!(has_voyage_fsr_ && is_voyage_cold_spot(cur_x_, cur_y_))) {
                        long_press_active_ = true;
                        last_drag_emit_ms_ = now_ms();
                        last_drag_x_ = cur_x_;
                        last_drag_y_ = cur_y_;
                        return {EventType::LongPress, cur_x_, cur_y_};
                    }
                }
            }
            return {};
        }

        for (size_t i = 0; i < devices_.size(); ++i) {
            if (!(pfds[i].revents & POLLIN)) continue;
            input_event ev{};
            while (::read(devices_[i].fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
                InputEvent out = handle_ev(devices_[i], ev);
                if (out.type != EventType::None) return out;
            }
        }
        return {};
    }

private:
    InputEvent handle_ev(const DeviceNode& dev, const input_event& ev) {
        if (ev.type == EV_KEY) {
            // Only trigger on key-down (value == 1), ignore auto-repeat (2) and release (0)
            if (ev.value == 1) {
                int64_t t = now_ms();
                if (ev.code == VOYAGE_KEY_PAGEDOWN || ev.code == OASIS_KEY_NEXT) {
                    if (t - last_key_ms_ < 200) return {};
                    last_key_ms_ = t;
                    return {EventType::NextPage, 0, 0};
                }
                if (ev.code == VOYAGE_KEY_PAGEUP || ev.code == OASIS_KEY_PREV) {
                    if (t - last_key_ms_ < 200) return {};
                    last_key_ms_ = t;
                    return {EventType::PrevPage, 0, 0};
                }
                if (ev.code == VOYAGE_KEY_POWER) {
                    if (t - last_power_ms_ < 500) return {};
                    last_power_ms_ = t;
                    return {EventType::Sleep, 0, 0};
                }
            }
            if (ev.code == BTN_TOUCH) {
                if (ev.value == 1) {
                    touch_active_ = true;
                    touch_started_ = false;
                    long_press_active_ = false;
                    moved_too_far_ = false;
                    touch_down_ms_ = now_ms();
                } else if (ev.value == 0 && touch_active_) {
                    touch_active_ = false;
                    return finish_touch();
                }
            }
        } else if (ev.type == EV_ABS && dev.is_touch) {
            if (ev.code == ABS_MT_TRACKING_ID) {
                if (ev.value >= 0) {
                    touch_active_ = true;
                    touch_started_ = false;
                    long_press_active_ = false;
                    moved_too_far_ = false;
                    touch_down_ms_ = now_ms();
                } else if (touch_active_) {
                    touch_active_ = false;
                    return finish_touch();
                }
            } else if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                int span = (dev.max_x - dev.min_x) > 0 ? (dev.max_x - dev.min_x) : screen_w_;
                cur_x_ = (ev.value - dev.min_x) * screen_w_ / span;
                if (!touch_started_) { start_x_ = cur_x_; }
            } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                int span = (dev.max_y - dev.min_y) > 0 ? (dev.max_y - dev.min_y) : screen_h_;
                cur_y_ = (ev.value - dev.min_y) * screen_h_ / span;
                if (!touch_started_) { start_y_ = cur_y_; touch_started_ = true; }
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT && dev.is_touch && touch_active_ && touch_started_) {
            if (!long_press_active_ && !moved_too_far_) {
                if (std::abs(cur_x_ - start_x_) > 36 || std::abs(cur_y_ - start_y_) > 36) {
                    moved_too_far_ = true;
                } else if (now_ms() - touch_down_ms_ >= 360) {
                    if (!(has_voyage_fsr_ && is_voyage_cold_spot(cur_x_, cur_y_))) {
                        long_press_active_ = true;
                        last_drag_emit_ms_ = now_ms();
                        last_drag_x_ = cur_x_;
                        last_drag_y_ = cur_y_;
                        return {EventType::LongPress, cur_x_, cur_y_};
                    }
                }
            } else if (long_press_active_) {
                int64_t t = now_ms();
                if (t - last_drag_emit_ms_ >= 55 &&
                    (std::abs(cur_x_ - last_drag_x_) >= 12 || std::abs(cur_y_ - last_drag_y_) >= 12)) {
                    last_drag_emit_ms_ = t;
                    last_drag_x_ = cur_x_;
                    last_drag_y_ = cur_y_;
                    return {EventType::DragMove, cur_x_, cur_y_};
                }
            }
        }
        return {};
    }

    InputEvent finish_touch() {
        if (!touch_started_) return {};
        if (long_press_active_) {
            long_press_active_ = false;
            return {EventType::DragEnd, cur_x_, cur_y_};
        }
        if (has_voyage_fsr_ && is_voyage_cold_spot(cur_x_, cur_y_)) return {};
        int dx = cur_x_ - start_x_;
        int dy = cur_y_ - start_y_;
        int swipe_threshold = std::max(70, screen_w_ / 12);
        if (std::abs(dx) > swipe_threshold || std::abs(dy) > swipe_threshold) {
            if (std::abs(dx) >= std::abs(dy)) {
                return {dx < 0 ? EventType::SwipeLeft : EventType::SwipeRight, cur_x_, cur_y_};
            } else {
                return {dy < 0 ? EventType::SwipeUp : EventType::SwipeDown, cur_x_, cur_y_};
            }
        }
        return {EventType::Tap, cur_x_, cur_y_};
    }

    int screen_w_ = 1072;
    int screen_h_ = 1448;
    std::vector<DeviceNode> devices_;
    bool has_voyage_fsr_ = false;
    int64_t last_key_ms_ = 0;
    int64_t last_power_ms_ = 0;
    bool touch_active_ = false;
    bool touch_started_ = false;
    bool long_press_active_ = false;
    bool moved_too_far_ = false;
    int64_t touch_down_ms_ = 0;
    int64_t last_drag_emit_ms_ = 0;
    int last_drag_x_ = 0, last_drag_y_ = 0;
    int start_x_ = 0, start_y_ = 0;
    int cur_x_ = 0, cur_y_ = 0;
};

std::unique_ptr<Input> create_input() {
    return std::make_unique<KindleInput>();
}

} // namespace wr
#endif
