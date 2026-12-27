// claw-bridge: translate controller input into keys while Browser, Terminal, the AI
// app or a setup overlay has focus. The launcher and games read the native gamepad.
//
// Event-driven, no polling: focus and window titles come from the compositor
// (wlr-foreign-toplevel), keys go out through a virtual keyboard
// (zwp_virtual_keyboard_v1), launcher app state through inotify and controller
// hotplug through inotify on /dev/input. The only timers are held-stick key repeat
// and the escalation after asking an app to close.
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

extern char **environ;

#define DEAD_ZONE 18000
#define REPEAT_DELAY_MS 330
#define REPEAT_INTERVAL_MS 100
#define MAX_PADS 16
#define MAX_TOPLEVELS 64

static const char *launcher_state = "/home/claw/.local/state/claw/sdl-launcher.json";
static const char *keyboard_state = "/run/user/1000/claw-sdl-keyboard.json";
static const char *keyboard_fifo = "/run/user/1000/claw-sdl-keyboard.fifo";
static const char *claw_keyboard = "/home/claw/.local/bin/claw-keyboard";
static const char *home_sequence = "/home/claw/.local/state/claw/sdl-home.seq";

enum mode { M_NONE, M_TERMINAL, M_BROWSER, M_WIFI, M_BLUETOOTH, M_SCREENCAST, M_AGY };
static const char *const mode_names[] = {"None", "terminal", "browser", "wifi", "bluetooth", "screencast", "agy"};

enum key {
    K_NONE, K_RETURN, K_TAB, K_ESCAPE, K_LEFT, K_RIGHT, K_UP, K_DOWN, K_PAGE_UP,
    K_PAGE_DOWN, K_HOME, K_F13, K_F14, K_F15, K_F16, K_F20, K_C, K_R, K_MINUS,
    K_EQUAL, K_COUNT
};
static const char *const key_names[K_COUNT] = {
    "", "Return", "Tab", "Escape", "Left", "Right", "Up", "Down", "Page_Up",
    "Page_Down", "Home", "F13", "F14", "F15", "F16", "F20", "c", "r", "minus", "equal",
};
enum { MOD_SHIFT = 1, MOD_CTRL = 4, MOD_ALT = 8 };

struct stroke { enum key key; bool shift; };

// Everything with side effects goes through here, so tests can record it.
struct ops {
    enum mode (*target)(void);            // overlay in front right now
    bool (*keyboard_visible)(void);
    void (*key)(enum key key, unsigned mods);
    void (*keyboard_command)(const char *command);  // FIFO of the PNG keyboard
    void (*keyboard_signal)(const char *what);      // show / hide / toggle
    void (*return_launcher)(void);
    void (*sleep_ms)(int ms);
    bool (*edp_osk_visible)(void);   // touch keyboard on the handheld screen (eDP-1)
    void (*edp_osk_hide)(void);
};
static struct ops ops;
static enum mode dispatch_mode = M_NONE;
static char last_title[768];  // "app_id: title" of the active toplevel, lower case

static void logf_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void logf_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

// ---- pure decisions (mirrors the former Python bridge) ---------------------

static enum mode mode_from_title(const char *title) {
    static const struct { const char *text; bool prefix; enum mode mode; } rules[] = {
        {"claw-terminal:", true, M_TERMINAL}, {"claw-browser:", true, M_BROWSER},
        {"claw-agy:", true, M_AGY},
        {": wi-fi setup", false, M_WIFI}, {": bluetooth setup", false, M_BLUETOOTH},
        {": screencast", false, M_SCREENCAST},
    };
    const size_t length = strlen(title);
    for (size_t i = 0; i < sizeof rules / sizeof *rules; ++i) {
        const size_t n = strlen(rules[i].text);
        if (rules[i].prefix ? strncmp(title, rules[i].text, n) == 0
                            : (length >= n && strcmp(title + length - n, rules[i].text) == 0))
            return rules[i].mode;
    }
    return M_NONE;
}

static bool browser_on_home(void) {
    return strncmp(last_title, "claw-browser: browser home", 26) == 0;
}

// A focused video tile can also appear in Browser Home's title.
static bool browser_movie_title(void) {
    return !browser_on_home() &&
           (strstr(last_title, "prime video") != NULL || strstr(last_title, "youtube") != NULL);
}

static bool browser_back_title(void) {
    return strncmp(last_title, "claw-browser: browser home \xc2\xb7 back", 34) == 0;
}

// Nintendo's physical B is south; Xbox-layout physical B is east.
static void face_buttons(unsigned vendor, int *a, int *b) {
    *a = vendor == 0x057e ? BTN_EAST : BTN_SOUTH;
    *b = vendor == 0x057e ? BTN_SOUTH : BTN_EAST;
}

static bool dispatch_allowed(void) {
    return dispatch_mode != M_NONE && ops.target() == dispatch_mode;
}

static void type_key(enum key key, bool shift) {
    if (!dispatch_allowed()) return;
    logf_line("send %s shift=%s", key_names[key], shift ? "True" : "False");
    ops.key(key, shift ? MOD_SHIFT : 0);
}

static void combo(unsigned modifier, enum key key) {
    if (!dispatch_allowed()) return;
    logf_line("send %s+%s", modifier == MOD_CTRL ? "ctrl" : modifier == MOD_ALT ? "alt" : "shift",
              key_names[key]);
    ops.key(key, modifier);
}

static void return_launcher(void) {
    if (dispatch_allowed()) ops.return_launcher();
}

static void show_keyboard(void) {
    if (dispatch_allowed()) ops.keyboard_signal("show");
}

static void browser_home(void) {
    // Firefox's home page is the local Browser Home; Alt+Home works in kiosk mode.
    combo(MOD_ALT, K_HOME);
    ops.sleep_ms(550);
    type_key(K_F20, false);
    show_keyboard();
}

static void keyboard_send(const char *command) {
    static const char *const allowed[] = {"left", "right", "up", "down", "accept", "back", "next-layer", "hide"};
    for (size_t i = 0; i < sizeof allowed / sizeof *allowed; ++i)
        if (strcmp(command, allowed[i]) == 0) { ops.keyboard_command(command); return; }
}

static void keyboard_button(int code, unsigned vendor) {
    int a, b;
    face_buttons(vendor, &a, &b);
    if (code == a || code == BTN_START) keyboard_send("accept");
    else if (code == b) keyboard_send("back");
    else if (code == BTN_WEST || code == BTN_TL || code == BTN_TR) keyboard_send("next-layer");
    else if (code == BTN_NORTH) keyboard_send("hide");
}

static bool edp_osk_visible(void) { return ops.edp_osk_visible && ops.edp_osk_visible(); }

// B while the eDP-1 touch keyboard is up only hides it; the next B goes back as usual.
static bool b_hides_edp_osk(int code, unsigned vendor) {
    int a, b;
    face_buttons(vendor, &a, &b);
    if (code != b || ops.keyboard_visible() || !edp_osk_visible()) return false;
    logf_line("B hides the eDP-1 keyboard");
    ops.edp_osk_hide();
    return true;
}

static void terminal_button(int code, unsigned vendor) {
    if (!dispatch_allowed()) return;
    int a, b;
    face_buttons(vendor, &a, &b);
    if (code == b) {
        ops.keyboard_signal("hide");
        return_launcher();  // checks focus again: hiding may have moved it
    } else if (code == a || code == BTN_START) type_key(K_RETURN, false);
    else if (code == BTN_WEST) ops.keyboard_signal("toggle");
    else if (code == BTN_NORTH) type_key(K_TAB, false);
    else if (code == BTN_TL) type_key(K_PAGE_UP, true);
    else if (code == BTN_TR) type_key(K_PAGE_DOWN, true);
    else if (code == BTN_SELECT) combo(MOD_CTRL, K_C);
}

// AGY app: B goes back Home like Terminal, L/R and Y move between
// controls, Select closes a menu.
static void ai_button(int code, unsigned vendor) {
    if (!dispatch_allowed()) return;
    int a, b;
    face_buttons(vendor, &a, &b);
    if (code == b) {
        ops.keyboard_signal("hide");
        return_launcher();  // checks focus again: hiding may have moved it
    } else if (code == a || code == BTN_START) type_key(K_RETURN, false);
    else if (code == BTN_WEST) ops.keyboard_signal("toggle");
    else if (code == BTN_NORTH || code == BTN_TR) type_key(K_TAB, false);
    else if (code == BTN_TL) type_key(K_TAB, true);
    else if (code == BTN_SELECT) type_key(K_ESCAPE, false);
}

static void send_axis(struct stroke stroke) {
    if (!dispatch_allowed()) return;
    if (ops.keyboard_visible()) {
        const char *command = stroke.shift ? NULL
            : stroke.key == K_LEFT ? "left" : stroke.key == K_RIGHT ? "right"
            : stroke.key == K_UP ? "up" : stroke.key == K_DOWN ? "down" : NULL;
        if (command) keyboard_send(command);
        return;
    }
    type_key(stroke.key, stroke.shift);
}

static void button(int code, enum mode mode, unsigned vendor, const char *name) {
    dispatch_mode = mode;
    if (!dispatch_allowed()) return;
    if (ops.keyboard_visible()) { keyboard_button(code, vendor); return; }
    if (b_hides_edp_osk(code, vendor)) return;
    if (mode == M_TERMINAL) { terminal_button(code, vendor); return; }
    if (mode == M_AGY) { ai_button(code, vendor); return; }
    int a, b;
    face_buttons(vendor, &a, &b);
    logf_line("button %s code=%d mode=%s", name, code, mode_names[mode]);
    if (mode == M_BROWSER) {
        const bool home = browser_on_home();
        // B: back one page; on Browser Home it returns to the launcher.
        if (code == b) { if (home) return_launcher(); else combo(MOD_ALT, K_LEFT); return; }
        if (code == BTN_TL && !home) combo(MOD_ALT, K_LEFT);
        else if (code == BTN_TR && !home) combo(MOD_ALT, K_RIGHT);
        else if (code == BTN_WEST || code == BTN_NORTH) {
            if (home) { type_key(K_F20, false); show_keyboard(); }
            else if (code == BTN_WEST) browser_home();
            else combo(MOD_CTRL, K_R);
        } else if (code == a) type_key(K_RETURN, false);
        else if (code == BTN_START) type_key(K_TAB, false);
        return;
    }
    // Setup overlays (Wi-Fi, Bluetooth, Screencast dialogs).
    if (code == BTN_TL) type_key(K_TAB, true);
    else if (code == a || code == BTN_START) type_key(K_RETURN, false);
    else if (code == b || code == BTN_SELECT) type_key(K_ESCAPE, false);
    else if (code == BTN_TR || code == BTN_NORTH || code == BTN_WEST) type_key(K_TAB, false);
}

static struct stroke axis(int code, int value, enum mode mode, bool home) {
    if (mode == M_AGY) mode = M_BROWSER;  // Tab and scrolling for web content
    const struct stroke none = {K_NONE, false};
    if (ops.keyboard_visible()) { mode = M_NONE; home = false; }  // "keyboard": plain arrows
#define PICK(neg, pos, threshold) \
    (value < -(threshold) ? (neg) : value > (threshold) ? (pos) : none)
    if (mode == M_TERMINAL && code == ABS_RY)
        return PICK(((struct stroke){K_PAGE_UP, true}), ((struct stroke){K_PAGE_DOWN, true}), DEAD_ZONE);
    if (mode == M_BROWSER && home) {
        if (code == ABS_X || code == ABS_HAT0X)
            return PICK(((struct stroke){K_F13, false}), ((struct stroke){K_F14, false}), code == ABS_X ? DEAD_ZONE : 0);
        if (code == ABS_Y || code == ABS_HAT0Y)
            return PICK(((struct stroke){K_F15, false}), ((struct stroke){K_F16, false}), code == ABS_Y ? DEAD_ZONE : 0);
    }
    if (code == ABS_HAT0X)
        return mode == M_BROWSER ? PICK(((struct stroke){K_TAB, true}), ((struct stroke){K_TAB, false}), 0)
                                 : PICK(((struct stroke){K_LEFT, false}), ((struct stroke){K_RIGHT, false}), 0);
    if (code == ABS_HAT0Y) return PICK(((struct stroke){K_UP, false}), ((struct stroke){K_DOWN, false}), 0);
    if (code == ABS_X)
        return mode == M_BROWSER ? PICK(((struct stroke){K_TAB, true}), ((struct stroke){K_TAB, false}), DEAD_ZONE)
                                 : PICK(((struct stroke){K_LEFT, false}), ((struct stroke){K_RIGHT, false}), DEAD_ZONE);
    if (code == ABS_Y) return PICK(((struct stroke){K_UP, false}), ((struct stroke){K_DOWN, false}), DEAD_ZONE);
    if (code == ABS_RY) return PICK(((struct stroke){K_PAGE_UP, false}), ((struct stroke){K_PAGE_DOWN, false}), DEAD_ZONE);
#undef PICK
    return none;
}

// ---- small file helpers ----------------------------------------------------

static ssize_t read_small(const char *path, char *buffer, size_t size) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t total = 0, n;
    while ((size_t)total < size - 1 && (n = read(fd, buffer + total, size - 1 - total)) != 0) {
        if (n < 0) { if (errno == EINTR) continue; close(fd); return -1; }
        total += n;
    }
    close(fd);
    buffer[total] = 0;
    return total;
}

// Value of a top-level "key": in the small flat JSON files the launcher and the
// keyboard write; returns a pointer just past the colon (spaces skipped).
static const char *json_value(const char *json, const char *key) {
    char pattern[64];
    snprintf(pattern, sizeof pattern, "\"%s\"", key);
    const char *at = strstr(json, pattern);
    if (!at) return NULL;
    at += strlen(pattern);
    while (*at == ' ' || *at == '\t') ++at;
    if (*at != ':') return NULL;
    ++at;
    while (*at == ' ' || *at == '\t') ++at;
    return at;
}

static bool json_bool(const char *json, const char *key) {
    const char *value = json_value(json, key);
    return value && strncmp(value, "true", 4) == 0;
}

static long json_int(const char *json, const char *key) {
    const char *value = json_value(json, key);
    if (!value || !isdigit((unsigned char)*value)) return -1;
    return strtol(value, NULL, 10);
}

static bool process_comm(long pid, const char *expected) {
    char path[64], comm[64];
    snprintf(path, sizeof path, "/proc/%ld/comm", pid);
    if (read_small(path, comm, sizeof comm) <= 0) return false;
    comm[strcspn(comm, "\n")] = 0;
    return strcmp(comm, expected) == 0;
}

// Only launcher apps need the bridge.
static bool app_running(void) {
    char json[512];
    if (read_small(launcher_state, json, sizeof json) <= 0) return true;  // unknown: watch
    const long pid = json_int(json, "pid");
    if (pid <= 0) return true;
    if (process_comm(pid, "claw-launcher")) return json_bool(json, "app");
    if (json_bool(json, "game")) return false;  // a game replaced the launcher
    return true;
}

static bool keyboard_visible_real(void) {
    struct stat info;
    if (lstat(keyboard_state, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid() ||
        (info.st_mode & 07777) != 0600)
        return false;
    char json[512];
    if (read_small(keyboard_state, json, sizeof json) <= 0) return false;
    const long pid = json_int(json, "pid");
    return json_bool(json, "visible") && pid > 0 && process_comm(pid, "wvkbd-claw");
}

static const char *edp_osk_state = "/run/user/1000/claw-osk-edp.json";
static const char *edp_osk_fifo = "/run/user/1000/claw-osk-edp.fifo";

static bool edp_osk_visible_real(void) {
    char json[512];
    if (read_small(edp_osk_state, json, sizeof json) <= 0 || !strstr(json, "\"visible\":true")) return false;
    const char *p = strstr(json, "\"pid\":");
    const long pid = p ? strtol(p + 6, NULL, 10) : 0;
    return pid > 0 && kill((pid_t)pid, 0) == 0;
}

static void edp_osk_hide_real(void) {
    const int fd = open(edp_osk_fifo, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    if (write(fd, "hide\n", 5) < 0) { /* keyboard gone: nothing to do */ }
    close(fd);
}

static void keyboard_command_real(const char *command) {
    const int fd = open(keyboard_fifo, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return;
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISFIFO(info.st_mode) && info.st_uid == getuid() &&
        (info.st_mode & 07777) == 0600) {
        char line[32];
        const int n = snprintf(line, sizeof line, "%s\n", command);
        if (write(fd, line, (size_t)n) < 0) { /* keyboard gone: nothing to do */ }
    }
    close(fd);
}

// ---- subprocesses ----------------------------------------------------------

static void run_wait(char *const argv[], int timeout_ms) {
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    const int error = posix_spawn(&pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error) return;
    const int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (pidfd >= 0) {
        struct pollfd wait = {pidfd, POLLIN, 0};
        int ready;
        while ((ready = poll(&wait, 1, timeout_ms)) < 0 && errno == EINTR) {}
        if (ready == 0) kill(pid, SIGKILL);
        close(pidfd);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

// claw-touchpad runs a touch keyboard on the handheld screen while Firefox is open
// and keeps the launcher keyboard off the main screen then; keyboard requests go to it.
static bool edp_osk_running(void) {
    char json[512];
    if (read_small(edp_osk_state, json, sizeof json) <= 0) return false;
    const long pid = json_int(json, "pid");
    return pid > 0 && process_comm(pid, "wvkbd-claw");
}

static bool edp_osk_command(const char *what) {
    const int fd = open(edp_osk_fifo, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    char line[16];
    const int n = snprintf(line, sizeof line, "%s\n", what);
    const bool ok = write(fd, line, (size_t)n) == n;
    close(fd);
    return ok;
}

// The keyboard blocks USR1/USR2/RTMIN once its signal loop runs; signal it
// directly then, otherwise let claw-keyboard start it.
static void keyboard_signal_real(const char *what) {
    if (edp_osk_running() && edp_osk_command(what)) return;
    const int signal_number = strcmp(what, "show") == 0 ? SIGUSR2
                            : strcmp(what, "hide") == 0 ? SIGUSR1 : SIGRTMIN;
    char json[512];
    if (read_small(keyboard_state, json, sizeof json) > 0) {
        const long pid = json_int(json, "pid");
        char path[64], status[4096];
        snprintf(path, sizeof path, "/proc/%ld/status", pid);
        if (pid > 0 && process_comm(pid, "wvkbd-claw") && read_small(path, status, sizeof status) > 0) {
            const char *blocked = strstr(status, "\nSigBlk:");
            const unsigned long long mask = 1ULL << (SIGUSR1 - 1) | 1ULL << (SIGUSR2 - 1) | 1ULL << (SIGRTMIN - 1);
            if (blocked && (strtoull(blocked + 8, NULL, 16) & mask) == mask && kill((pid_t)pid, signal_number) == 0)
                return;
        }
    }
    char *argv[] = {(char *)claw_keyboard, (char *)what, NULL};
    run_wait(argv, strcmp(what, "show") == 0 ? 6000 : 2000);
}

static void sleep_ms_real(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

// ---- returning to the launcher ---------------------------------------------

// After B the old 0.25 s focus tick re-grabbed pads if the overlay stayed open;
// one deferred re-check does the same without a tick.
static long long focus_recheck = 0;

static void return_launcher_real(void) {
    char json[512];
    if (read_small(launcher_state, json, sizeof json) <= 0) return;
    const long pid = json_int(json, "pid");
    if (pid <= 0) return;
    if (process_comm(pid, "claw-launcher")) {
        // A launcher that still supervises its app ends it itself.
        const int fd = open(home_sequence, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return;
        char stamp[32];
        const int n = snprintf(stamp, sizeof stamp, "%lld", now_ms() * 1000000LL);
        if (write(fd, stamp, (size_t)n) < 0) { /* best effort */ }
        close(fd);
    } else if (json_bool(json, "app") && process_comm(pid, "claw-app-wait")) {
        // The launcher became claw-app-wait; it forwards TERM to the app's supervisor
        // and the session loop then starts a fresh launcher on the app's tile.
        if (kill((pid_t)pid, SIGTERM) == 0) logf_line("closing app (waiter %ld)", pid);
    }
}

// ---- Wayland: active toplevel and virtual keyboard -------------------------

struct toplevel {
    struct zwlr_foreign_toplevel_handle_v1 *handle;
    char app_id[128], title[512], pending_app_id[128], pending_title[512];
    bool activated, pending_activated, used;
};
static struct wl_display *display;
static struct wl_seat *seat;
static struct zwlr_foreign_toplevel_manager_v1 *toplevel_manager;
static struct zwp_virtual_keyboard_manager_v1 *keyboard_manager;
static struct zwp_virtual_keyboard_v1 *virtual_keyboard;
static struct toplevel toplevels[MAX_TOPLEVELS];
static bool focus_changed;

static void lower_copy(char *target, size_t size, const char *source) {
    size_t i = 0;
    for (; source[i] && i + 1 < size; ++i) target[i] = (char)tolower((unsigned char)source[i]);
    target[i] = 0;
}

static void update_active_title(void) {
    char title[sizeof last_title] = "";
    for (int i = 0; i < MAX_TOPLEVELS; ++i)
        if (toplevels[i].used && toplevels[i].activated) {
            char app_id[128], name[512];
            lower_copy(app_id, sizeof app_id, toplevels[i].app_id);
            lower_copy(name, sizeof name, toplevels[i].title);
            snprintf(title, sizeof title, "%s: %s", app_id, name);
        }
    if (strcmp(title, last_title) != 0) {
        snprintf(last_title, sizeof last_title, "%s", title);
        focus_changed = true;
    }
}

static void handle_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *title) {
    (void)h;
    struct toplevel *t = data;
    snprintf(t->pending_title, sizeof t->pending_title, "%s", title);
}
static void handle_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, const char *app_id) {
    (void)h;
    struct toplevel *t = data;
    snprintf(t->pending_app_id, sizeof t->pending_app_id, "%s", app_id);
}
static void handle_output(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_output *o) {
    (void)data; (void)h; (void)o;
}
static void handle_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h, struct wl_array *state) {
    (void)h;
    struct toplevel *t = data;
    t->pending_activated = false;
    uint32_t *entry;
    wl_array_for_each(entry, state)
        if (*entry == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) t->pending_activated = true;
}
static void handle_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) {
    (void)h;
    struct toplevel *t = data;
    memcpy(t->app_id, t->pending_app_id, sizeof t->app_id);
    memcpy(t->title, t->pending_title, sizeof t->title);
    t->activated = t->pending_activated;
    update_active_title();
}
static void handle_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h) {
    struct toplevel *t = data;
    zwlr_foreign_toplevel_handle_v1_destroy(h);
    memset(t, 0, sizeof *t);
    update_active_title();
}
static void handle_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                          struct zwlr_foreign_toplevel_handle_v1 *parent) {
    (void)data; (void)h; (void)parent;
}
static const struct zwlr_foreign_toplevel_handle_v1_listener toplevel_listener = {
    .title = handle_title, .app_id = handle_app_id, .output_enter = handle_output,
    .output_leave = handle_output, .state = handle_state, .done = handle_done,
    .closed = handle_closed, .parent = handle_parent,
};

static void handle_toplevel(void *data, struct zwlr_foreign_toplevel_manager_v1 *m,
                            struct zwlr_foreign_toplevel_handle_v1 *handle) {
    (void)data; (void)m;
    for (int i = 0; i < MAX_TOPLEVELS; ++i)
        if (!toplevels[i].used) {
            toplevels[i].used = true;
            toplevels[i].handle = handle;
            zwlr_foreign_toplevel_handle_v1_add_listener(handle, &toplevel_listener, &toplevels[i]);
            return;
        }
    zwlr_foreign_toplevel_handle_v1_destroy(handle);  // more windows than slots: ignore
}
static void handle_finished(void *data, struct zwlr_foreign_toplevel_manager_v1 *m) {
    (void)data;
    zwlr_foreign_toplevel_manager_v1_destroy(m);
    toplevel_manager = NULL;
}
static const struct zwlr_foreign_toplevel_manager_v1_listener manager_listener = {
    .toplevel = handle_toplevel, .finished = handle_finished,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
    (void)data;
    if (strcmp(interface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
        toplevel_manager = wl_registry_bind(registry, name, &zwlr_foreign_toplevel_manager_v1_interface,
                                            version < 3 ? version : 3);
        zwlr_foreign_toplevel_manager_v1_add_listener(toplevel_manager, &manager_listener, NULL);
    } else if (strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        keyboard_manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    } else if (strcmp(interface, wl_seat_interface.name) == 0 && !seat) {
        seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    }
}
static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data; (void)registry; (void)name;
}
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};

// One keycode per keysym the bridge sends (protocol key = XKB keycode - 8),
// with standard modifiers from the "complete" types/compat, as wtype does.
static int write_keymap(char *buffer, size_t size) {
    int n = snprintf(buffer, size, "xkb_keymap {\nxkb_keycodes \"(unnamed)\" {\nminimum = 8;\nmaximum = %d;\n",
                     8 + K_COUNT);
    for (int k = 1; k < K_COUNT && n > 0 && (size_t)n < size; ++k)
        n += snprintf(buffer + n, size - (size_t)n, "<K%d> = %d;\n", k, 8 + k);
    n += snprintf(buffer + n, size - (size_t)n,
                  "};\nxkb_types \"(unnamed)\" { include \"complete\" };\n"
                  "xkb_compatibility \"(unnamed)\" { include \"complete\" };\n"
                  "xkb_symbols \"(unnamed)\" {\n");
    for (int k = 1; k < K_COUNT && (size_t)n < size; ++k)
        n += snprintf(buffer + n, size - (size_t)n, "key <K%d> {[%s]};\n", k, key_names[k]);
    n += snprintf(buffer + n, size - (size_t)n, "};\n};\n");
    return (size_t)n < size ? n : -1;
}

static bool create_virtual_keyboard(void) {
    if (virtual_keyboard) return true;
    if (!keyboard_manager || !seat) return false;
    char keymap[4096];
    const int length = write_keymap(keymap, sizeof keymap);
    const int fd = memfd_create("claw-bridge-keymap", MFD_CLOEXEC);
    if (length < 0 || fd < 0) { if (fd >= 0) close(fd); return false; }
    if (write(fd, keymap, (size_t)length + 1) != length + 1) { close(fd); return false; }
    virtual_keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(keyboard_manager, seat);
    zwp_virtual_keyboard_v1_keymap(virtual_keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)length + 1);
    close(fd);
    wl_display_roundtrip(display);
    return true;
}

static void key_real(enum key key, unsigned mods) {
    if (key <= K_NONE || key >= K_COUNT || !create_virtual_keyboard()) return;
    const uint32_t time = (uint32_t)now_ms();
    if (mods) zwp_virtual_keyboard_v1_modifiers(virtual_keyboard, mods, 0, 0, 0);
    zwp_virtual_keyboard_v1_key(virtual_keyboard, time, (uint32_t)key, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(virtual_keyboard, time, (uint32_t)key, WL_KEYBOARD_KEY_STATE_RELEASED);
    if (mods) zwp_virtual_keyboard_v1_modifiers(virtual_keyboard, 0, 0, 0, 0);
    wl_display_roundtrip(display);
}

static enum mode target_real(void) {
    // Fresh state, as the old per-action `wlrctl toplevel list` gave.
    if (display) wl_display_roundtrip(display);
    return mode_from_title(last_title);
}

// ---- controllers -----------------------------------------------------------

struct pad {
    int fd;
    bool grabbed;
    unsigned vendor;
    char path[64], name[128];
    struct { struct stroke stroke; long long due; } held[ABS_CNT];
    bool zoom_down[2];
};
static struct pad pads[MAX_PADS];
static int pad_count;

#define BITS_LONG (sizeof(long) * 8)
static bool test_bit(const unsigned long *bits, int bit) {
    return bits[bit / BITS_LONG] >> (bit % BITS_LONG) & 1;
}

static void close_pad(int index) {
    if (pads[index].grabbed) ioctl(pads[index].fd, EVIOCGRAB, 0);
    close(pads[index].fd);
    pads[index] = pads[--pad_count];
}

static void close_pads(void) {
    while (pad_count) close_pad(pad_count - 1);
}

/* BTN_SOUTH in the kernel's sysfs capability bitmap, so only pads get opened (opening an
   evdev node can resume its device): 1 yes, 0 no, -1 unknown. */
static int sysfs_gamepad(const char *name) {
    char path[96], line[1024];
    snprintf(path, sizeof path, "/sys/class/input/%.32s/device/capabilities/key", name);
    FILE *file = fopen(path, "re");
    if (!file) return -1;
    const bool read = fgets(line, sizeof line, file) != NULL;
    fclose(file);
    if (!read) return -1;
    unsigned long words[KEY_CNT / BITS_LONG + 1];
    size_t count = 0;
    for (char *token = strtok(line, " \n"); token && count < sizeof words / sizeof *words; token = strtok(NULL, " \n"))
        words[count++] = strtoul(token, NULL, 16);  /* most significant long first */
    const size_t index = BTN_SOUTH / BITS_LONG;
    if (index >= count) return 0;
    return words[count - 1 - index] >> (BTN_SOUTH % BITS_LONG) & 1;
}

static void scan_pads(void) {
    bool seen[MAX_PADS] = {false};
    DIR *dir = opendir("/dev/input");
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (strncmp(entry->d_name, "event", 5) != 0 || strlen(entry->d_name) > 32) continue;
        char path[64];
        snprintf(path, sizeof path, "/dev/input/%.32s", entry->d_name);
        int known = -1;
        for (int i = 0; i < pad_count; ++i) if (strcmp(pads[i].path, path) == 0) known = i;
        if (known >= 0) { seen[known] = true; continue; }
        if (pad_count == MAX_PADS || sysfs_gamepad(entry->d_name) == 0) continue;
        const int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long keys[(KEY_CNT + BITS_LONG - 1) / BITS_LONG] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !test_bit(keys, BTN_SOUTH)) { close(fd); continue; }
        struct pad *pad = &pads[pad_count];
        memset(pad, 0, sizeof *pad);
        pad->fd = fd;
        snprintf(pad->path, sizeof pad->path, "%s", path);
        struct input_id id;
        if (ioctl(fd, EVIOCGID, &id) == 0) pad->vendor = id.vendor;
        if (ioctl(fd, EVIOCGNAME(sizeof pad->name - 1), pad->name) < 0) snprintf(pad->name, sizeof pad->name, "?");
        seen[pad_count++] = true;
        logf_line("connected %s %s", pad->path, pad->name);
    }
    closedir(dir);
    for (int i = pad_count - 1; i >= 0; --i)
        if (!seen[i]) close_pad(i);
}

static bool pad_keys_down(const struct pad *pad) {
    unsigned long keys[(KEY_CNT + BITS_LONG - 1) / BITS_LONG] = {0};
    if (ioctl(pad->fd, EVIOCGKEY(sizeof keys), keys) < 0) return true;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; ++i) if (keys[i]) return true;
    return false;
}

// ---- main loop -------------------------------------------------------------

static enum mode mode = M_NONE;
static bool home_mode, movie_mode, back_sent, active = true;

static void release_pads(void) {
    for (int i = 0; i < pad_count; ++i)
        if (pads[i].grabbed && ioctl(pads[i].fd, EVIOCGRAB, 0) == 0) pads[i].grabbed = false;
}

static void clear_held(void) {
    for (int i = 0; i < pad_count; ++i) {
        memset(pads[i].held, 0, sizeof pads[i].held);
        pads[i].zoom_down[0] = pads[i].zoom_down[1] = false;
    }
}

// What the former 0.25 s focus tick did, now run on every focus/app change.
static void focus_update(void) {
    enum mode new_mode = active ? mode_from_title(last_title) : M_NONE;
    const bool new_home = new_mode == M_BROWSER && browser_on_home();
    if (new_mode != M_BROWSER || new_home) movie_mode = false;
    else if (browser_movie_title()) movie_mode = true;
    const bool passthru = new_mode == M_BROWSER && movie_mode && !ops.keyboard_visible();
    if (new_mode != mode || new_home != home_mode) {
        logf_line("focus %s -> %s", mode_names[mode], mode_names[new_mode]);
        clear_held();
        if (new_mode == M_NONE) release_pads();
        mode = dispatch_mode = new_mode;
        home_mode = new_home;
    }
    if (passthru) {
        clear_held();
        release_pads();
    }
    // Browser Home's Back button (touch or controller) sets this title.
    const bool back = mode == M_BROWSER && browser_back_title();
    if (back && !back_sent) return_launcher();
    back_sent = back;
    // A starts the app in the launcher; let it see A's release before grabbing.
    if (mode != M_NONE && !passthru)
        for (int i = 0; i < pad_count; ++i)
            if (!pads[i].grabbed && !pad_keys_down(&pads[i]) && ioctl(pads[i].fd, EVIOCGRAB, 1) == 0) {
                pads[i].grabbed = true;
                logf_line("controller grabbed %s", pads[i].name);
            }
}

static void handle_pad_event(struct pad *pad, const struct input_event *event, long long now) {
    if (mode == M_NONE) return;
    if (!pad->grabbed) {
        // Movie passthru: antimicrox has the pad, but its profile leaves B to us.
        if (mode == M_BROWSER && movie_mode && event->type == EV_KEY && event->value == 1) {
            int a, b;
            face_buttons(pad->vendor, &a, &b);
            if (event->code == b) {
                dispatch_mode = mode;
                if (!b_hides_edp_osk(event->code, pad->vendor)) combo(MOD_ALT, K_LEFT);
            }
        }
        return;
    }
    if (event->type == EV_KEY && event->value == 1) {
        int a, b;
        face_buttons(pad->vendor, &a, &b);
        const bool osk_back = event->code == b && !ops.keyboard_visible() && edp_osk_visible();
        // B off Browser Home is page back (see button()); keep the grab then.
        const bool page_back = event->code == b && mode == M_BROWSER && !ops.keyboard_visible() &&
                               !browser_on_home();
        button(event->code, mode, pad->vendor, pad->name);
        if (event->code == b && !page_back && !osk_back) {
            mode = dispatch_mode = M_NONE;
            clear_held();
            release_pads();
            focus_recheck = now + 250;
        }
    } else if (event->type == EV_ABS) {
        if (mode == M_BROWSER && (event->code == ABS_Z || event->code == ABS_RZ)) {
            // Left/right triggers zoom out/in once per squeeze.
            bool *down = &pad->zoom_down[event->code == ABS_RZ];
            if (event->value > 180 && !*down) {
                if (!browser_on_home()) combo(MOD_CTRL, event->code == ABS_Z ? K_MINUS : K_EQUAL);
                *down = true;
            } else if (event->value < 70 && *down) {
                *down = false;
            }
            return;
        }
        if (event->code >= ABS_CNT) return;
        const struct stroke stroke = axis(event->code, event->value, mode, home_mode);
        struct stroke *held = &pad->held[event->code].stroke;
        if (stroke.key != held->key || stroke.shift != held->shift) {
            if (stroke.key != K_NONE) {
                send_axis(stroke);
                // Keep the address field selected when a stick is held on Browser Home.
                const bool hold = home_mode && stroke.key >= K_F13 && stroke.key <= K_F16;
                pad->held[event->code].due = hold ? LLONG_MAX : now + REPEAT_DELAY_MS;
            }
            *held = stroke;
        }
    }
}

static long long next_repeat(void) {
    long long due = LLONG_MAX;
    for (int i = 0; i < pad_count; ++i)
        for (int code = 0; code < ABS_CNT; ++code)
            if (pads[i].held[code].stroke.key != K_NONE && pads[i].held[code].due < due) due = pads[i].held[code].due;
    if (focus_recheck && focus_recheck < due) due = focus_recheck;
    return due;
}

static void run_repeats(long long now) {
    for (int i = 0; i < pad_count; ++i)
        for (int code = 0; code < ABS_CNT; ++code)
            if (pads[i].held[code].stroke.key != K_NONE && now >= pads[i].held[code].due) {
                send_axis(pads[i].held[code].stroke);
                pads[i].held[code].due = now + REPEAT_INTERVAL_MS;
            }
    if (focus_recheck && now >= focus_recheck) {
        focus_recheck = 0;
        focus_changed = true;
    }
}

static bool relevant_state_event(int fd) {
    char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    const char *name = strrchr(launcher_state, '/') + 1;
    bool relevant = false;
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0)
        for (char *at = buffer; at < buffer + n;) {
            const struct inotify_event *event = (const struct inotify_event *)at;
            if (event->len && strcmp(event->name, name) == 0) relevant = true;
            at += sizeof *event + event->len;
        }
    return relevant;
}

// A pad node appeared in /dev/input, or udev made one readable (IN_ATTRIB). The kernel's
// own uevent comes ~20 ms before udev sets the node's group, too early to open as claw.
static bool input_hotplug(int fd) {
    char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool relevant = false;
    ssize_t n;
    while ((n = read(fd, buffer, sizeof buffer)) > 0)
        for (char *at = buffer; at < buffer + n;) {
            const struct inotify_event *event = (const struct inotify_event *)at;
            if (event->len && strncmp(event->name, "event", 5) == 0) relevant = true;
            at += sizeof *event + event->len;
        }
    return relevant;
}

#ifndef CLAW_TEST
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    ops = (struct ops){target_real, keyboard_visible_real, key_real, keyboard_command_real,
                       keyboard_signal_real, return_launcher_real, sleep_ms_real,
                       edp_osk_visible_real, edp_osk_hide_real};
    display = wl_display_connect(NULL);
    if (!display) { fprintf(stderr, "claw-bridge: no Wayland display\n"); return 1; }
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);  // initial toplevels and their state
    if (!toplevel_manager) { fprintf(stderr, "claw-bridge: compositor lacks wlr-foreign-toplevel\n"); return 1; }

    char directory[PATH_MAX];
    snprintf(directory, sizeof directory, "%s", launcher_state);
    *strrchr(directory, '/') = 0;
    const int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0 || inotify_add_watch(watch, directory, IN_MOVED_TO | IN_CLOSE_WRITE) < 0) {
        fprintf(stderr, "claw-bridge: cannot watch %s\n", directory);
        return 1;
    }
    int hotplug = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (hotplug >= 0 && inotify_add_watch(hotplug, "/dev/input", IN_CREATE | IN_ATTRIB) < 0) { close(hotplug); hotplug = -1; }

    active = app_running();
    if (active) scan_pads();
    focus_update();
    for (;;) {
        while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        struct pollfd fds[3 + MAX_PADS];
        int count = 0;
        fds[count++] = (struct pollfd){wl_display_get_fd(display), POLLIN, 0};
        fds[count++] = (struct pollfd){watch, POLLIN, 0};
        fds[count++] = (struct pollfd){hotplug, POLLIN, 0};
        const int first_pad = count;
        for (int i = 0; i < pad_count; ++i) fds[count++] = (struct pollfd){pads[i].fd, POLLIN, 0};
        const long long due = next_repeat(), now = now_ms();
        const int timeout = due == LLONG_MAX ? -1 : due <= now ? 0 : (int)(due - now);
        const int ready = poll(fds, (nfds_t)count, timeout);
        if (ready < 0 && errno != EINTR) { wl_display_cancel_read(display); break; }
        if (ready > 0 && fds[0].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) break;
        } else {
            wl_display_cancel_read(display);
        }
        if (wl_display_dispatch_pending(display) < 0) break;
        if (ready > 0 && fds[1].revents & POLLIN && relevant_state_event(watch)) {
            const bool was = active;
            active = app_running();
            if (active && !was) scan_pads();
            focus_changed = true;
        }
        if (ready > 0 && hotplug >= 0 && fds[2].revents & POLLIN && input_hotplug(hotplug) && active) {
            scan_pads();
            focus_changed = true;  // grab new pads
        }
        if (focus_changed) {
            focus_changed = false;
            focus_update();
            if (!active && mode == M_NONE) close_pads();  // nothing needs them: read them twice never
        }
        const long long tick = now_ms();
        for (int i = count - 1; i >= first_pad; --i) {
            if (!fds[i].revents) continue;
            const int index = i - first_pad;
            if (index >= pad_count || pads[index].fd != fds[i].fd) continue;
            struct input_event events[64];
            ssize_t n;
            bool gone = false;
            while ((n = read(pads[index].fd, events, sizeof events)) > 0)
                for (size_t e = 0; e < (size_t)n / sizeof *events; ++e) handle_pad_event(&pads[index], &events[e], tick);
            if (n < 0 && errno == ENODEV) gone = true;
            if (fds[i].revents & (POLLERR | POLLHUP)) gone = true;
            if (gone) close_pad(index);
            else if (mode != M_NONE && !pads[index].grabbed) focus_update();  // A released: grab now
        }
        run_repeats(now_ms());
        if (focus_changed) { focus_changed = false; focus_update(); }
    }
    return 1;
}
#endif
