#pragma once
#include "events.hpp"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include <poll.h>

namespace claw {
struct Area { int x = 0, y = 0, w = 0, h = 0; };
struct Preedit { std::string text; int cursor_begin = -1, cursor_end = -1; };
// XRGB8888 pixels for the next frame; stride in pixels.
struct Canvas { std::uint32_t* pixels = nullptr; int width = 0, height = 0, stride = 0; };

// The launcher's one window: a fullscreen xdg toplevel (app_id claw-launcher, title Claw: the
// labwc rules and the bridge match them) with an opaque wl_shm surface, no decorations and no
// cursor. Hidden windows (--self-test, --capture) open no Wayland connection at all and draw
// into plain memory of the window size instead.
class Window {
public:
    Window(EventQueue& queue, bool hidden, int width, int height);
    ~Window();
    Window(const Window&) = delete;
    Window& operator=(const Window&) = delete;
    bool offscreen() const;
    bool mapped() const;
    bool activated() const;  // xdg_toplevel ACTIVATED: the compositor's focus
    void size(int& width, int& height) const;
    void resize(int width, int height);  // offscreen only
    Canvas canvas();                     // a free shared-memory buffer (memory when hidden)

    void show();                         // maps (again) and waits for the compositor's configure
    void hide();                         // unmaps; the compositor's focus goes with it
    void raise();                        // xdg-activation, as SDL_RaiseWindow
    void swap();                         // shows the last canvas()
    // As SDL_StartTextInput/StopTextInput/SetTextInputArea: typed text arrives only while
    // active, and zwp_text_input_v3 tells the compositor, whose input method (wvkbd-claw
    // --auto) shows and hides the onscreen keyboard with it.
    void start_text_input(bool sensitive = false);
    void stop_text_input();
    bool text_input_active() const;
    const Preedit& preedit() const;
    void set_text_input_area(const Area& area);
    Area text_input_area() const;
    // One poll() serves everything: prepare() flushes requests and appends this window's
    // descriptors; every prepare() must be followed by dispatch() with the same vector.
    void prepare(std::vector<pollfd>& fds);
    void dispatch(const std::vector<pollfd>& fds);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace claw
