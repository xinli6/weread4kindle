#include "hal/input.hpp"
#include "core/log.hpp"

#ifdef TARGET_KINDLE
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace wr {

namespace {

constexpr int VOYAGE_KEY_PAGEUP   = 104; // KEY_PAGEUP (fsr_keypad)
constexpr int VOYAGE_KEY_PAGEDOWN = 109; // KEY_PAGEDOWN (fsr_keypad)
constexpr int OASIS_KEY_NEXT      = 191; // KEY_F21 (Kindle Oasis / legacy)
constexpr int OASIS_KEY_PREV      = 193; // KEY_F23 (Kindle Oasis / legacy)
constexpr int VOYAGE_KEY_POWER    = 116; // KEY_POWER

constexpr size_t kBitsPerLong = sizeof(unsigned long) * 8;
inline bool test_ev_bit(const unsigned long* bits, int bit) {
    return (bits[bit / kBitsPerLong] & (1UL << (bit % kBitsPerLong))) != 0;
}

// Fire-and-forget non-blocking lipc-set-prop -i com.lab126.powerd <prop> <val>
// Uses double-fork so there is zero blocking and zero zombie process accumulation.
void spawn_powerd_int_prop(const char* prop, int val) {
    pid_t pid = ::fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t grand = ::fork();
        if (grand == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDOUT_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            char vbuf[24];
            std::snprintf(vbuf, sizeof(vbuf), "%d", val);
            ::execlp("lipc-set-prop", "lipc-set-prop", "-i", "com.lab126.powerd", prop, vbuf, nullptr);
            ::_exit(127);
        }
        ::_exit(0);
    }
    ::waitpid(pid, nullptr, 0);
}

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

        // Start Kindle powerd LIPC monitor for true deep sleep / wake (Power button,
        // magnetic Hall cover, and native inactivity auto-sleep).
        start_powerd_monitor();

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

            unsigned long key_bits[(KEY_MAX / kBitsPerLong) + 1] = {};
            unsigned long sw_bits[(SW_MAX / kBitsPerLong) + 1] = {};
            ::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
            ::ioctl(fd, EVIOCGBIT(EV_SW, sizeof(sw_bits)), sw_bits);

            bool has_power_key = test_ev_bit(key_bits, VOYAGE_KEY_POWER) ||
                                 low_name.find("pwr") != std::string::npos ||
                                 low_name.find("power") != std::string::npos ||
                                 low_name.find("onkey") != std::string::npos;
            bool has_lid_switch = test_ev_bit(sw_bits, SW_LID) ||
                                  low_name.find("hall") != std::string::npos ||
                                  low_name.find("lid") != std::string::npos;
            bool has_page_keys = test_ev_bit(key_bits, VOYAGE_KEY_PAGEUP) ||
                                 test_ev_bit(key_bits, VOYAGE_KEY_PAGEDOWN) ||
                                 test_ev_bit(key_bits, OASIS_KEY_NEXT) ||
                                 test_ev_bit(key_bits, OASIS_KEY_PREV);

            DeviceNode node;
            node.fd = fd;
            node.name = dev_name;

            if (low_name.find("fsr") != std::string::npos) {
                node.is_pagepress = true;
                has_voyage_fsr_ = true;
            } else if (has_page_keys) {
                node.is_pagepress = true;
            } else if (lipc_fd_ < 0 && has_power_key) {
                // Fallback only if lipc-wait-event monitor could not start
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
                // Exclusively grab touch and pure PagePress devices so Amazon UI/Xorg
                // never receives touch-through taps. NEVER grab power-button or Hall-cover
                // devices so Kindle powerd can handle true hardware deep sleep & cover wake!
                bool should_grab = node.is_touch || (!has_power_key && !has_lid_switch);
                if (should_grab && ::ioctl(fd, EVIOCGRAB, 1) == 0) {
                    node.grabbed = true;
                }
                log_info("KindleInput", "Opened " + path + " (" + dev_name + ")" +
                         (node.is_touch ? " [TOUCH]" : "") +
                         (node.is_pagepress ? " [KEYS/PAGEPRESS]" : "") +
                         (node.grabbed ? " [GRABBED]" : " [SHARED]"));
                devices_.push_back(node);
            } else {
                ::close(fd);
            }
        }
        return !devices_.empty();
    }

    void shutdown() override {
        stop_powerd_monitor();
        for (auto& d : devices_) {
            if (d.fd >= 0) {
                if (d.grabbed) ::ioctl(d.fd, EVIOCGRAB, 0);
                ::close(d.fd);
            }
        }
        devices_.clear();
    }

    InputEvent poll(int timeout_ms) override {
        // First drain any already-buffered powerd LIPC event line
        InputEvent lipc_ev = pop_lipc_event();
        if (lipc_ev.type != EventType::None) return lipc_ev;

        if (devices_.empty() && lipc_fd_ < 0) {
            ::usleep(static_cast<useconds_t>(timeout_ms * 1000));
            return {};
        }

        std::vector<pollfd> pfds;
        pfds.reserve(devices_.size() + (lipc_fd_ >= 0 ? 1 : 0));
        for (const auto& d : devices_) {
            pfds.push_back({d.fd, POLLIN, 0});
        }
        const size_t lipc_idx = pfds.size();
        if (lipc_fd_ >= 0) {
            pfds.push_back({lipc_fd_, POLLIN, 0});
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
                        notify_powerd_activity();
                        return {EventType::LongPress, cur_x_, cur_y_};
                    }
                }
            }
            return {};
        }

        // Check powerd LIPC events first (highest priority for sleep/wake)
        if (lipc_fd_ >= 0 && (pfds[lipc_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            char buf[256];
            ssize_t n;
            bool eof = false;
            while ((n = ::read(lipc_fd_, buf, sizeof(buf))) > 0) {
                lipc_buf_.append(buf, static_cast<size_t>(n));
            }
            if (n == 0 || (pfds[lipc_idx].revents & (POLLHUP | POLLERR))) {
                eof = true;
            }
            lipc_ev = pop_lipc_event();
            if (eof) {
                log_warn("KindleInput", "powerd LIPC monitor pipe closed unexpectedly");
                stop_powerd_monitor();
            }
            if (lipc_ev.type != EventType::None) return lipc_ev;
        }

        for (size_t i = 0; i < devices_.size(); ++i) {
            if (!(pfds[i].revents & POLLIN)) continue;
            input_event ev{};
            while (::read(devices_[i].fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
                InputEvent out = handle_ev(devices_[i], ev);
                if (out.type != EventType::None) {
                    if (out.type != EventType::Sleep && out.type != EventType::Wake) {
                        notify_powerd_activity();
                    }
                    return out;
                }
            }
        }
        return {};
    }

    void set_direct_drag_mode(bool enabled) override {
        direct_drag_mode_ = enabled;
    }

private:
    void start_powerd_monitor() {
        int fds[2];
        if (::pipe(fds) != 0) return;
        pid_t pid = ::fork();
        if (pid < 0) {
            ::close(fds[0]);
            ::close(fds[1]);
            return;
        }
        if (pid == 0) {
            ::close(fds[0]);
            ::dup2(fds[1], STDOUT_FILENO);
            ::close(fds[1]);
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, STDIN_FILENO);
                ::dup2(devnull, STDERR_FILENO);
                if (devnull > STDERR_FILENO) ::close(devnull);
            }
            ::execlp("lipc-wait-event", "lipc-wait-event", "-m",
                     "com.lab126.powerd", "goingToScreenSaver,outOfScreenSaver", nullptr);
            ::_exit(127);
        }
        ::close(fds[1]);
        int flags = ::fcntl(fds[0], F_GETFL, 0);
        if (flags >= 0) ::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
        lipc_fd_ = fds[0];
        lipc_pid_ = pid;
        log_info("KindleInput", "Started powerd LIPC sleep/wake monitor (pid=" + std::to_string(pid) + ")");
    }

    void stop_powerd_monitor() {
        if (lipc_fd_ >= 0) {
            ::close(lipc_fd_);
            lipc_fd_ = -1;
        }
        if (lipc_pid_ > 0) {
            ::kill(lipc_pid_, SIGTERM);
            ::waitpid(lipc_pid_, nullptr, 0);
            lipc_pid_ = -1;
        }
        lipc_buf_.clear();
    }

    InputEvent pop_lipc_event() {
        size_t nl;
        while ((nl = lipc_buf_.find('\n')) != std::string::npos) {
            std::string line = lipc_buf_.substr(0, nl);
            lipc_buf_.erase(0, nl + 1);
            if (line.find("goingToScreenSaver") != std::string::npos) {
                log_info("KindleInput", "powerd event: goingToScreenSaver");
                return {EventType::Sleep, 0, 0};
            }
            if (line.find("outOfScreenSaver") != std::string::npos) {
                log_info("KindleInput", "powerd event: outOfScreenSaver");
                return {EventType::Wake, 0, 0};
            }
        }
        return {};
    }

    void notify_powerd_activity() {
        if (lipc_fd_ < 0) return;
        int64_t t = now_ms();
        // Reset Kindle powerd T1 inactivity timer at most once every 30 seconds
        // so grabbed touch/PagePress input keeps the device awake while reading,
        // while allowing native auto-sleep when idle.
        if (t - last_powerd_ping_ms_ >= 30000) {
            last_powerd_ping_ms_ = t;
            spawn_powerd_int_prop("touchScreenSaverTimeout", 1);
        }
    }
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
                    // When powerd LIPC monitor is active, let powerd own Power button
                    // so it triggers true hardware suspend-to-RAM via goingToScreenSaver.
                    if (lipc_fd_ >= 0) return {};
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
                if (direct_drag_mode_ &&
                    (std::abs(cur_x_ - start_x_) > 16 || std::abs(cur_y_ - start_y_) > 16)) {
                    long_press_active_ = true;
                    last_drag_emit_ms_ = now_ms();
                    last_drag_x_ = cur_x_;
                    last_drag_y_ = cur_y_;
                    return {EventType::DragStart, start_x_, start_y_};
                }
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
    int lipc_fd_ = -1;
    pid_t lipc_pid_ = -1;
    std::string lipc_buf_;
    int64_t last_powerd_ping_ms_ = 0;
    int64_t last_key_ms_ = 0;
    int64_t last_power_ms_ = 0;
    bool touch_active_ = false;
    bool touch_started_ = false;
    bool long_press_active_ = false;
    bool moved_too_far_ = false;
    bool direct_drag_mode_ = false;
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
