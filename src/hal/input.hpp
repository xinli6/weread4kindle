#pragma once
#include <memory>

namespace wr {

enum class EventType {
    None,
    NextPage,     // Voyage PagePress Down or right tap/swipe-left
    PrevPage,     // Voyage PagePress Up or left tap/swipe-right
    Tap,          // Raw screen tap (x, y in screen coordinates)
    SwipeLeft,
    SwipeRight,
    SwipeUp,
    SwipeDown,
    LongPress,    // Finger held stationary >= 360ms (starts text highlight selection)
    DragStart,    // Immediate drag start (used for dragging selection handles without 360ms wait)
    DragMove,     // Finger moving during drag (updates selection in real time)
    DragEnd,      // Finger lifted after drag (shows highlight action bar)
    MenuToggle,
    Sleep,
    Wake,
    Quit
};

struct InputEvent {
    EventType type = EventType::None;
    int x = 0;
    int y = 0;
};

class Input {
public:
    virtual ~Input() = default;
    virtual bool init(int screen_w, int screen_h) = 0;
    virtual void shutdown() = 0;

    // Wait up to timeout_ms for an input event; returns EventType::None on timeout.
    virtual InputEvent poll(int timeout_ms) = 0;

    // When enabled (e.g. while text selection handles are visible), finger movement >16px
    // immediately emits DragStart/DragMove/DragEnd instead of requiring a 360ms LongPress.
    virtual void set_direct_drag_mode(bool /*enabled*/) {}
};

std::unique_ptr<Input> create_input();

} // namespace wr
