#pragma once
#include "events.hpp"
#include <chrono>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <poll.h>

struct input_event;

namespace claw {
struct PadIdentity { unsigned vendor = 0, product = 0; std::string name, path; };

// Gamepads read straight from evdev. A node is a pad when it reports BTN_SOUTH, as in the
// bridge; it is opened read-only and never grabbed (the bridge grabs while Browser/Terminal
// run). Nothing is read until update(): the event loop decides when, as with SDL's manual
// gamepad updates. Hotplug comes from inotify on the directory, so an idle pad set costs nothing.
class Pads {
public:
    explicit Pads(EventQueue& queue, std::filesystem::path directory = "/dev/input");
    ~Pads();
    Pads(const Pads&) = delete;
    Pads& operator=(const Pads&) = delete;
    int watch_fd() const;  // -1: no hotplug wakeups, the caller polls
    void poll_fds(std::vector<pollfd>& fds) const;
    // Reads node changes and every pad, queueing PadAdded/Removed/Button/Axis events. Without
    // focus, presses and stick movements away from centre are dropped and releases still count
    // (SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS=0); allow_background lifts that for tests.
    // True means input was lost: cancel pending gestures before consuming more events.
    bool update(bool focused,bool resync=false);
    void allow_background(bool allow) { background_ = allow; }
    std::vector<int> ids() const;
    bool connected(int id) const { return devices_.count(id) != 0; }
    const PadIdentity* identity(int id) const;
    bool button(int id, PadButton button) const;
    int axis(int id, PadAxis axis) const;
    // Test hooks: a pipe-backed pad (or an adopted fd) read exactly like an evdev node.
    // Attaching and detaching queue PadAdded/PadRemoved at once, like SDL's virtual joysticks.
    int attach_virtual(const PadIdentity& identity, int fd = -1);
    bool detach_virtual(int id);
    bool set_virtual_button(int id, PadButton button, bool down);
    bool set_virtual_axis(int id, PadAxis axis, int value);
private:
    struct Device;
    void scan(bool accept_presses);
    void retry_scan_on_error(int error);
    void open_node(const std::string& name,bool accept_presses);
    void read(Device&, bool focused);
    bool consume_event(Device&, const input_event&, bool focused);
    void set_button(Device&, PadButton, bool down, bool focused);
    void set_axis(Device&, PadAxis, int value, bool focused);
    void remove(int id);
    bool write_event(Device&, int type, int code, int value);
    EventQueue& queue_;
    std::filesystem::path directory_;
    std::map<int, std::unique_ptr<Device>> devices_;
    std::vector<int> gone_;
    int watch_ = -1, next_id_ = 1;
    std::chrono::steady_clock::time_point next_scan_{};
    bool retry_scan_ = false;
    bool background_ = false, resynced_ = false;
};
} // namespace claw
