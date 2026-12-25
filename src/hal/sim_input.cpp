#include "hal/input.hpp"
#include "core/log.hpp"

#ifndef TARGET_KINDLE
#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace wr {

class SimInput : public Input {
public:
    ~SimInput() override { shutdown(); }

    bool init(int screen_w, int screen_h) override {
        screen_w_ = screen_w;
        screen_h_ = screen_h;
        if (::isatty(STDIN_FILENO)) {
            ::tcgetattr(STDIN_FILENO, &orig_termios_);
            termios raw = orig_termios_;
            raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
            ::tcsetattr(STDIN_FILENO, TCSANOW, &raw);
            raw_mode_ = true;
        }
        log_info("SimInput", "Simulator controls: [n/Space]=Next [p]=Prev [m]=Menu [1-8]=Select [q]=Quit");
        return true;
    }

    void shutdown() override {
        if (raw_mode_) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios_);
            raw_mode_ = false;
        }
    }

    InputEvent poll(int timeout_ms) override {
        pollfd pfd{STDIN_FILENO, POLLIN, 0};
        if (::poll(&pfd, 1, timeout_ms) <= 0) return {};
        char ch = 0;
        if (::read(STDIN_FILENO, &ch, 1) != 1) return {};

        switch (ch) {
            case 'n': case ' ': case 'j': return {EventType::NextPage, 0, 0};
            case 'p': case 'k':           return {EventType::PrevPage, 0, 0};
            case 'm':                     return {EventType::MenuToggle, 0, 0};
            case 'q':                     return {EventType::Quit, 0, 0};
            default:
                if (ch >= '1' && ch <= '8') {
                    int idx = ch - '1';
                    // Synthesize a tap on row `idx` of the bookshelf list
                    return {EventType::Tap, screen_w_ / 2, 180 + idx * 145};
                }
                break;
        }
        return {};
    }

private:
    int screen_w_ = 1072;
    int screen_h_ = 1448;
    termios orig_termios_{};
    bool raw_mode_ = false;
};

std::unique_ptr<Input> create_input() {
    return std::make_unique<SimInput>();
}

} // namespace wr
#endif
