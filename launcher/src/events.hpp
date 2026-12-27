#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>

namespace claw {
// The launcher's own event queue: what SDL's queue delivered before. Everything is produced on
// the one event-loop thread; only the panel worker reaches it, through an eventfd.
enum class EventType : std::uint8_t {
    Quit, Home, Child, Control, Panel,
    PadAdded, PadRemoved, PadButtonDown, PadButtonUp, PadAxis,
    FingerDown, FingerUp, FingerMotion, FingerCanceled,
    KeyDown, KeyUp, Text,
    MouseMotion, MouseButtonDown, MouseButtonUp, MouseWheel,
    FocusGained, FocusLost, Resized, Exposed,
    AppRaised  // SIGUSR1 from browser.sh: the app is in front of the launcher now
};
// Positional face buttons as SDL named them (south = A on Xbox, B on Nintendo).
enum class PadButton : std::uint8_t { South, East, West, North, Guide, DpadUp, DpadDown, DpadLeft, DpadRight, RightShoulder, Count };
enum class PadAxis : std::uint8_t { LeftX, LeftY, Count };
struct AppEvent {
    AppEvent() = default;
    AppEvent(EventType kind, int source = 0, int detail = 0) : type(kind), which(source), code(detail) {}
    EventType type = EventType::Quit;
    int which = 0;          // pad id or panel kind
    int code = 0;           // PadButton, PadAxis or mouse button
    int value = 0;          // axis value, -32768..32767
    int other_axis = 0;     // perpendicular axis at the time of this event
    bool nintendo = false;  // button layout when the event was queued
    std::int64_t finger = 0;
    float x = 0, y = 0;     // finger position normalised to the window, as SDL reported it
    std::uint32_t key = 0;  // xkb keysym
    std::string text;       // typed UTF-8 or a test-control command
};
class EventQueue {
public:
    void push(AppEvent event) { events_.push_back(std::move(event)); }
    bool poll(AppEvent& event) {
        if (events_.empty()) return false;
        event = std::move(events_.front()); events_.pop_front(); return true;
    }
    bool empty() const { return events_.empty(); }
    // Keep hotplug notifications and synthetic controls (device zero).
    void discard_pad_input() {
        events_.erase(std::remove_if(events_.begin(),events_.end(),[](const AppEvent& event) {
            return event.which>0 && (event.type==EventType::PadButtonDown ||
                event.type==EventType::PadButtonUp || event.type==EventType::PadAxis);
        }),events_.end());
    }
    // Drops the queued events of one pad (the self-test's polling probe).
    void discard_pad(int id) {
        events_.erase(std::remove_if(events_.begin(), events_.end(), [id](const AppEvent& event) {
            return event.which == id && event.type >= EventType::PadAdded && event.type <= EventType::PadAxis;
        }), events_.end());
    }
private:
    std::deque<AppEvent> events_;
};
} // namespace claw
