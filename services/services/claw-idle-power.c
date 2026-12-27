// claw-idle-power: dim and turn off the internal backlight at idle Home.
//
// The display is most of the idle draw. Measured 4 Oct 2026 on battery in the
// menu: 4.28 W at full brightness, 3.00 W at 30 %, 2.41 W at 5 %. CPU and GPU
// already sit idle there (package 1.2 W, GPU in RC6 >99 %).
//
// Any button, stick, trigger, touch or key restores the previous brightness at
// once. Nothing is dimmed while a game, the browser, any program started from
// the launcher, a protected session or Miracast casting is active.
//
// Wait for evdev input and hotplug events, with timers for the fade and the
// Home and application checks. While dimmed, also recheck for apps opened
// without a local input event (for example, over SSH).
//
// Installed as /usr/local/sbin/claw-idle-power, run by /etc/sv/claw-idle-power.
// `claw-idle-power --watch SECONDS` only prints detected input, for diagnosis.
// Environment: CLAW_IDLE_DIM_AFTER (60), CLAW_IDLE_LOW_AFTER (119), CLAW_IDLE_STATE,
// CLAW_IDLE_PROC_ROOT, CLAW_IDLE_BACKLIGHT, CLAW_IDLE_CPU (the paths for tests).
// Tests: tests/claw_idle_power_test.c includes this file with CLAW_TEST defined.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIM_LEVEL 0.30   // of the brightness in use before dimming
#define OFF_AFTER 119   // leave one second for the activity checks and fade
#define RECHECK 20.0     // seconds between checks while dimmed or after a failed attempt
#define FADE_STEPS 8
#define FADE_STEP 0.04   // seconds per fade step; input aborts the fade
#define MAX_LAUNCHERS 64
#define MAX_PPIDS 4096   // more live processes: a second /proc pass finds launcher children
#define EPP_FILE "cpufreq/energy_performance_preference"

static const char *g_backlight = "/sys/class/backlight/intel_backlight";
static const char *g_cpu = "/sys/devices/system/cpu";
static const char *g_state = "/run/claw-idle-power.state";
static const char *g_miracast = "/run/claw-miracast-original-brightness";
static const char *g_proc = "/proc";
static const char *g_input_dir = "/dev/input";
static char *g_check_idle_cmd[] = {
    "/opt/claw-sdl-launcher/services/build/claw-activity-check",
    "/proc", "/run/claw-update-inhibit", NULL,
};
static char *const g_check_home_cmd[] = {
    "/usr/bin/chpst", "-u", "claw", "/bin/sh", "-c",
    "state=/home/claw/.local/state/claw/sdl-launcher.json; "
    "test -f \"$state\" && "
    "/bin/grep -Eq ',\"visible\":true,\"page\":\"home\",\"app\":false,\"game\":false}$' \"$state\" || exit 1; "
    "for socket in /run/user/1000/wayland-*; do "
    "  if [ -S \"$socket\" ] && { [ -z \"${display-}\" ] || [ \"$socket\" -nt \"$display\" ]; }; then "
    "    display=$socket; "
    "  fi; "
    "done; "
    "test -n \"${display-}\" && "
    "windows=$(XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=\"${display##*/}\" /usr/bin/wlrctl toplevel list) && "
    "test \"$windows\" = 'claw-launcher: Claw'",
    NULL,
};
static char *const *g_check_idle = g_check_idle_cmd;
static char *const *g_check_home = g_check_home_cmd;
static double g_dim_after = 60, g_low_after = OFF_AFTER;
static double g_recheck = RECHECK, g_check_timeout = 0.25;  // variables only so tests can shorten them

static volatile sig_atomic_t g_stop;  // SIGTERM/SIGINT arrived
static const sigset_t *g_waitmask;    // mask inside ppoll, the only place signals are delivered
static int g_log_fd = 1;

struct panel {
    int stage, has_saved, has_written;  // stage 0 untouched, 1 dim, 2 off
    int wake_pending;
    double wake_retry;
    long long saved, written;           // brightness before dimming; last value this service wrote
    char epp[32 * 36];                  // per-CPU preferences before dimming
};
static struct panel *g_panel;  // restored when the service dies, like the Python `finally`
static void panel_wake(struct panel *p, const char *why);

// ---- basics ------------------------------------------------------------------

static double mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void write_all(int fd, const char *p, size_t n) {
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return;  // a full or closed log never stops the service
        p += w;
        n -= (size_t)w;
    }
}

__attribute__((format(printf, 1, 2))) static void log_msg(const char *fmt, ...) {
    if (g_log_fd < 0) return;
    char buf[2048];
    time_t now = time(NULL);
    struct tm tm;
    size_t n = strftime(buf, sizeof buf, "[%Y-%m-%dT%H:%M:%S] ", localtime_r(&now, &tm));
    size_t room = sizeof buf - n - 1;
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(buf + n, room, fmt, ap);
    va_end(ap);
    if (m > 0) n += (size_t)m < room ? (size_t)m : room - 1;
    buf[n++] = '\n';
    int flags = fcntl(g_log_fd, F_GETFL);
    if (flags < 0) return;
    if (!(flags & O_NONBLOCK) && fcntl(g_log_fd, F_SETFL, flags | O_NONBLOCK) < 0) return;
    write_all(g_log_fd, buf, n);
    if (!(flags & O_NONBLOCK)) fcntl(g_log_fd, F_SETFL, flags);
}

// Where the Python raised an uncaught exception: report, restore the panel, exit 1.
__attribute__((noreturn)) static void fatal(const char *what, const char *path, int err) {
    static int dying;
    if (err) dprintf(2, "claw-idle-power: %s %s: %s\n", what, path, strerror(err));
    else dprintf(2, "claw-idle-power: %s %s\n", what, path);
    if (g_panel && g_panel->stage && !dying) {
        dying = 1;
        panel_wake(g_panel, "service stopping");
    }
    exit(1);
}

// Python str.isspace() for ASCII, as used by strip() and split().
static int py_space(int c) { return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f); }
static int is_digit(int c) { return c >= '0' && c <= '9'; }

static const char *strip(const char *s, size_t *len) {
    size_t n = *len;
    while (n && py_space((unsigned char)*s)) { s++; n--; }
    while (n && py_space((unsigned char)s[n - 1])) n--;
    *len = n;
    return s;
}

// Python int(text): surrounding whitespace, a sign, digits with single '_' between them.
static int parse_int(const char *s, size_t n, long long *out) {
    s = strip(s, &n);
    size_t i = 0;
    int neg = 0, digit = 0;
    unsigned long long v = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) neg = s[i++] == '-';
    for (; i < n; i++) {
        if (s[i] == '_' && digit && i + 1 < n) { digit = 0; continue; }
        if (!is_digit(s[i]) || v >= 100000000000000000ULL) return -1;
        v = v * 10 + (unsigned)(s[i] - '0');
        digit = 1;
    }
    if (!digit) return -1;
    *out = neg ? -(long long)v : (long long)v;
    return 0;
}

// Python float(text): whitespace, '_' between digits, inf/nan; no hex or nan(...).
static int parse_float(const char *s, double *out) {
    size_t n = strlen(s), k = 0;
    char buf[128], *end;
    s = strip(s, &n);
    if (!n || n >= sizeof buf) return -1;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '_' && i && i + 1 < n && is_digit(s[i - 1]) && is_digit(s[i + 1])) continue;
        if (strchr("_xX(pP", s[i])) return -1;
        buf[k++] = s[i];
    }
    buf[k] = 0;
    *out = strtod(buf, &end);
    return end == buf || *end ? -1 : 0;
}

// Path.read_text of a small file, NUL-terminated: its length, or -1 with errno set.
static ssize_t read_small(int dirfd, const char *path, char *buf, size_t cap) {
    int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC);
    size_t n = 0;
    if (fd < 0) return -1;
    while (n < cap - 1) {
        size_t want = cap - 1 - n;
        ssize_t r = read(fd, buf + n, want);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        n += (size_t)r;
        if ((size_t)r < want) break;  // sysfs, procfs and regular files: a short read is the end
    }
    close(fd);
    buf[n] = 0;
    return (ssize_t)n;
}

// Path.write_text: create or truncate, write, close: 0, or -1 with errno set.
static int write_small(int dirfd, const char *path, const char *data, size_t len) {
    int fd = openat(dirfd, path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    while (len) {
        ssize_t w = write(fd, data, len);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) {
            int e = errno;
            close(fd);
            errno = e;
            return -1;
        }
        data += w;
        len -= (size_t)w;
    }
    return close(fd) < 0 && errno != EINTR ? -1 : 0;
}

// Allocation-free directory listing; one listing at a time (shared buffer).
static char g_dents[8192] __attribute__((aligned(8)));
struct dir_iter { int fd, err; ssize_t len, off; };

static const char *dir_next(struct dir_iter *it) {
    for (;;) {
        if (it->off < it->len) {
            struct dirent64 *d = (void *)(g_dents + it->off);
            it->off += d->d_reclen;
            return d->d_name;
        }
        it->len = getdents64(it->fd, g_dents, sizeof g_dents);
        if (it->len < 0) it->err = errno;
        it->off = 0;
        if (it->len <= 0) return NULL;
    }
}

// Blocks in ppoll up to timeout seconds (< 0: no timeout). Signals interrupt only here.
static int poll_wait(struct pollfd *fds, nfds_t n, double timeout) {
    int forever = !(timeout >= 0 && timeout < 1e9);
    double end = forever ? 0 : mono() + timeout, left = timeout;
    for (;;) {
        struct timespec ts = {0, 0};
        if (!forever && left > 0) {
            double ns = left * 1e9;
            long long whole = (long long)ns;
            if ((double)whole < ns) whole++;  // round up like Python's select(): never early
            ts.tv_sec = (time_t)(whole / 1000000000);
            ts.tv_nsec = (long)(whole % 1000000000);
        }
        int r = ppoll(fds, n, forever ? NULL : &ts, g_waitmask);
        if (r >= 0 || errno != EINTR || g_stop) return r;
        if (!forever) left = end - mono();
    }
}

// ---- input -------------------------------------------------------------------

struct rule { int32_t lo, hi, limit; };  // activity iff |2*value - (lo + hi)| > limit
struct rules {
    uint64_t ruled;                      // axes with a rule; any event on other axes counts
    struct rule r[ABS_CNT];
};

struct caps {
    uint8_t props[INPUT_PROP_CNT / 8], ev[EV_CNT / 8], key[KEY_CNT / 8], rel[REL_CNT / 8], abs[ABS_CNT / 8];
    struct input_absinfo absinfo[ABS_CNT];
};

struct device {
    int fd, dead;
    dev_t dev;
    ino_t ino;
    char node[24];                       // name in the input directory, e.g. event7
    struct rules rules;
};

static struct device *g_dev;
static int g_ndev, g_capacity, g_input_incomplete;
static int g_events = -1;                // NETLINK_KOBJECT_UEVENT socket
static struct pollfd g_extra[3], *g_pfd = g_extra;
static pid_t g_reconcile_pid = -1;
static double g_reconcile_started, g_reconcile_term;
static int g_reconcile_fd = -1, g_sigfd = -1;
static int g_restore_waiting, g_reconcile_done, g_reconcile_rc;

static int reap_reconcile(void) {
    if (g_reconcile_pid <= 0) return -1;
    int st;
    pid_t r;
    do r = waitpid(g_reconcile_pid, &st, WNOHANG); while (r < 0 && errno == EINTR);
    if (!r) {
        double now = mono();
        if (!g_reconcile_term && now >= g_reconcile_started + 5.0) {
            kill(g_reconcile_pid, SIGTERM);
            g_reconcile_term = now;
        } else if (g_reconcile_term > 0 && now >= g_reconcile_term + 1.0) {
            kill(g_reconcile_pid, SIGKILL);
            g_reconcile_term = -1;
        }
        return -1;
    }
    if (r < 0 && errno != ECHILD) return -1;
    if (g_reconcile_fd >= 0) close(g_reconcile_fd);
    g_reconcile_fd = g_reconcile_pid = -1;
    return r > 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static struct input_event g_evbuf[64];
static char g_ubuf[8192];

static int bit(const uint8_t *bits, unsigned n) { return (bits[n >> 3] >> (n & 7)) & 1; }

static int any_bit(const uint8_t *bits, unsigned count) {
    for (unsigned i = 0; i < count; i++)
        if (bit(bits, i)) return 1;
    return 0;
}

static int is_trigger(unsigned code) { return code == ABS_Z || code == ABS_RZ || code == ABS_GAS || code == ABS_BRAKE; }

// Per-axis centre and threshold so resting-stick noise is not counted as use.
// Python: triggers |v - min| > 0.15*span, other axes |v - (min+max)/2| > 0.30*span/2.
// Both equal |2v - c2| > floor(2*threshold) with an integer c2: no rounding changes.
static void axis_rules(const struct caps *c, struct rules *out) {
    int touch = bit(c->props, INPUT_PROP_DIRECT) || bit(c->key, BTN_TOUCH);
    out->ruled = 0;
    for (unsigned code = 0; code < ABS_CNT; code++) {
        if (!bit(c->abs, code)) continue;
        int64_t min = c->absinfo[code].minimum, max = c->absinfo[code].maximum, span = max - min;
        if (touch || (code >= ABS_HAT0X && code <= ABS_HAT3Y) || code >= ABS_MT_SLOT || span <= 0)
            continue;  // every event counts
        struct rule *r = &out->r[code];
        if (is_trigger(code) && min >= 0) {
            r->lo = r->hi = (int32_t)min;
            r->limit = (int32_t)(2.0 * (0.15 * (double)span));
        } else {
            r->lo = (int32_t)min;
            r->hi = (int32_t)max;
            r->limit = (int32_t)(0.30 * (double)span);
        }
        out->ruled |= 1ULL << code;
    }
}

static int is_activity(const struct input_event *e, const struct rules *r) {
    if (e->type == EV_KEY) return e->value == 1 || e->value == 2;
    if (e->type == EV_REL) return e->value != 0;
    if (e->type != EV_ABS) return 0;
    if (e->code >= ABS_CNT || !((r->ruled >> e->code) & 1)) return 1;
    const struct rule *a = &r->r[e->code];
    int64_t d = 2 * (int64_t)e->value - ((int64_t)a->lo + a->hi);
    return (d < 0 ? -d : d) > a->limit;
}

// Motion sensors are skipped (they never rest), so are devices without keys or axes.
static int caps_usable(const struct caps *c) {
    if (bit(c->props, INPUT_PROP_ACCELEROMETER)) return 0;
    return any_bit(c->key, KEY_MAX) || any_bit(c->rel, REL_CNT) || any_bit(c->abs, ABS_CNT);
}

static int read_caps(int fd, struct caps *c) {
    char name[256];
    memset(c, 0, sizeof *c);
    if (ioctl(fd, EVIOCGNAME(sizeof name), name) < 0 || ioctl(fd, EVIOCGBIT(0, sizeof c->ev), c->ev) < 0 ||
        ioctl(fd, EVIOCGPROP(sizeof c->props), c->props) < 0)
        return -1;
    if (bit(c->props, INPUT_PROP_ACCELEROMETER)) return 0;
    if (bit(c->ev, EV_KEY) && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof c->key), c->key) < 0 && errno == ENOMEM) return -1;
    if (bit(c->ev, EV_REL) && ioctl(fd, EVIOCGBIT(EV_REL, sizeof c->rel), c->rel) < 0 && errno == ENOMEM) return -1;
    if (bit(c->ev, EV_ABS)) {
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof c->abs), c->abs) < 0 && errno == ENOMEM) return -1;
        for (unsigned code = 0; code < ABS_CNT; code++)
            if (bit(c->abs, code)) ioctl(fd, EVIOCGABS(code), &c->absinfo[code]);
    }
    return 0;
}

// evdev.list_devices(): an existing character device we may read and write.
static int is_device_node(int dirfd, const char *node, struct stat *st) {
    if (fstatat(dirfd, node, st, 0) == 0) {
        if (!S_ISCHR(st->st_mode)) return 0;
        if (faccessat(dirfd, node, R_OK | W_OK, 0) == 0) return 1;
    }
    if (errno == ENOMEM || errno == EMFILE || errno == ENFILE) g_input_incomplete = 1;
    return 0;
}

static int grow_devices(void) {
    if (g_capacity > (INT_MAX - 3) / 2) return -1;
    int capacity = g_capacity ? g_capacity * 2 : 16;
    struct device *dev = reallocarray(g_dev, capacity, sizeof *dev);
    if (!dev) return -1;
    g_dev = dev;
    struct pollfd *fds = reallocarray(g_capacity ? g_pfd : NULL, capacity + 3, sizeof *fds);
    if (!fds) return -1;
    g_pfd = fds;
    g_capacity = capacity;
    return 0;
}

static void open_device(int dirfd, const char *node) {
    size_t len = strlen(node);
    struct caps c;
    if (len >= sizeof g_dev[0].node) return;
    int fd = openat(dirfd, node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EMFILE || errno == ENFILE || errno == ENOMEM) g_input_incomplete = 1;
        return;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || read_caps(fd, &c) < 0) {
        if (errno == ENOMEM) g_input_incomplete = 1;
        close(fd);
        return;
    }
    if (!caps_usable(&c)) { close(fd); return; }
    if (g_ndev == g_capacity && grow_devices() < 0) {
        g_input_incomplete = 1;
        close(fd);
        return;
    }
    struct device *d = &g_dev[g_ndev++];
    d->dev = st.st_dev;
    d->ino = st.st_ino;
    d->fd = fd;
    d->dead = 0;
    memcpy(d->node, node, len + 1);
    axis_rules(&c, &d->rules);
}

// Keep every input device open: close vanished nodes, open new ones.
static void rescan(void) {
    struct stat st;
    int dfd = open(g_input_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    g_input_incomplete = dfd < 0;
    for (int i = 0; i < g_ndev;) {
        if (dfd >= 0 && is_device_node(dfd, g_dev[i].node, &st) &&
            st.st_dev == g_dev[i].dev && st.st_ino == g_dev[i].ino) { i++; continue; }
        close(g_dev[i].fd);
        g_dev[i] = g_dev[--g_ndev];
    }
    if (dfd < 0) return;
    struct dir_iter it = {.fd = dfd};
    for (const char *name; (name = dir_next(&it));) {
        int known = 0;
        if (strncmp(name, "event", 5) != 0) continue;
        for (int i = 0; i < g_ndev && !known; i++) known = strcmp(g_dev[i].node, name) == 0;
        if (!known && is_device_node(dfd, name, &st)) open_device(dfd, name);
    }
    if (it.err) g_input_incomplete = 1;
    close(dfd);
}

// Kernel uevents, so new input devices are opened without periodic rescans.
#ifndef CLAW_TEST
static int hotplug_events(void) {
    struct sockaddr_nl addr = {.nl_family = AF_NETLINK, .nl_groups = 1};
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd >= 0 && bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) { close(fd); fd = -1; }
    return fd;
}
#endif

// Only uevents of evdev nodes (SUBSYSTEM=input, DEVNAME=input/event*) trigger a rescan.
static int input_hotplug(const char *msg, size_t len) {
    const char *p = memchr(msg, 0, len), *end = msg + len;
    int subsystem = 0, devname = 0;
    if (!p) return 0;
    for (p++; p < end;) {
        const char *z = memchr(p, 0, (size_t)(end - p));
        size_t n = z ? (size_t)(z - p) : (size_t)(end - p);
        if (n == 15 && !memcmp(p, "SUBSYSTEM=input", 15)) subsystem = 1;
        else if (n >= 19 && !memcmp(p, "DEVNAME=input/event", 19)) devname = 1;
        p += n + 1;
    }
    return subsystem && devname;
}

static void handle_uevent(short revents) {
    ssize_t n = recv(g_events, g_ubuf, sizeof g_ubuf, MSG_DONTWAIT);
    if ((revents & (POLLHUP | POLLNVAL)) || n == 0 ||
        (n < 0 && errno != ENOBUFS && errno != EINTR && (errno != EAGAIN || (revents & POLLERR)))) {
        close(g_events);
        g_events = -1;
    } else if (n < 0 && errno == ENOBUFS) rescan();  // the socket overflowed: uevents were lost
    else if (n >= 0 && input_hotplug(g_ubuf, (size_t)n)) rescan();
}

// Python repr() of a str: quote choice and escapes (ASCII exact, UTF-8 passed through).
static void py_repr(const char *s, char *out, size_t cap) {
    static const char hex[] = "0123456789abcdef";
    char q = strchr(s, '\'') && !strchr(s, '"') ? '"' : '\'';
    size_t n = 0;
#define PUT(ch) do { if (n + 1 < cap) out[n++] = (char)(ch); } while (0)
    PUT(q);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned c = *p;
        if (c == (unsigned char)q || c == '\\') { PUT('\\'); PUT(c); }
        else if (c == '\t' || c == '\n' || c == '\r') { PUT('\\'); PUT(c == '\t' ? 't' : c == '\n' ? 'n' : 'r'); }
        else if (c < 0x20 || c == 0x7f || (c == 0xc2 && ((p[1] >= 0x80 && p[1] <= 0xa0) || p[1] == 0xad))) {
            unsigned v = c == 0xc2 ? *++p : c;
            PUT('\\'); PUT('x'); PUT(hex[v >> 4]); PUT(hex[v & 15]);
        } else PUT(c);
    }
    PUT(q);
#undef PUT
    out[n] = 0;
}

static void log_input(const struct device *d, const struct input_event *e) {
    char name[256] = "", quoted[1100];
    if (ioctl(d->fd, EVIOCGNAME(sizeof name - 1), name) < 0) name[0] = 0;
    py_repr(name, quoted, sizeof quoted);
    log_msg("input %s/%s %s type=%d code=%d value=%d", g_input_dir, d->node, quoted, (int)e->type, (int)e->code,
            (int)e->value);
}

// Read everything queued. Bit 0: a real button/stick/touch/key event; bit 1: device gone.
static int drain(struct device *d, int watch) {
    int res = 0;
    for (int reads = 0; reads < 64; reads++) {
        ssize_t n = read(d->fd, g_evbuf, sizeof g_evbuf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno == EAGAIN ? res : res | 2;  // ENODEV: unplugged
        if (n == 0) return res | 2;
        size_t count = (size_t)n / sizeof g_evbuf[0];       // whole events only
        for (size_t i = 0; i < count && (watch || !(res & 1)); i++) {
            if (!is_activity(&g_evbuf[i], &d->rules)) continue;
            res |= 1;
            if (watch) log_input(d, &g_evbuf[i]);
        }
        if ((size_t)n < sizeof g_evbuf) break;
    }
    return res;
}

static void drop_dead(void) {
    int before = g_ndev;
    for (int i = 0; i < g_ndev;) {
        if (!g_dev[i].dead) { i++; continue; }
        close(g_dev[i].fd);
        g_dev[i] = g_dev[--g_ndev];
    }
    if (g_ndev != before) rescan();
}

// Wait up to timeout (< 0: forever); 1 if a real button/stick/touch/key event arrived.
static int wait_for_input(double timeout, int with_events, int child) {
    nfds_t n = 0;
    if (with_events && g_events < 0 && (timeout < 0 || timeout > 1.0)) timeout = 1.0;
    int events = with_events && g_events >= 0, ndev = g_ndev, active = 0;
    for (int i = 0; i < ndev; i++) g_pfd[n++] = (struct pollfd){g_dev[i].fd, POLLIN, 0};
    if (events) g_pfd[n++] = (struct pollfd){g_events, POLLIN, 0};
    if (child >= 0) g_pfd[n++] = (struct pollfd){child, POLLIN, 0};
    if (g_reconcile_fd >= 0) g_pfd[n++] = (struct pollfd){g_reconcile_fd, POLLIN, 0};
    else if (g_reconcile_pid > 0 && (timeout < 0 || timeout > 0.05)) timeout = 0.05;
    if (g_reconcile_pid > 0 && g_reconcile_term >= 0) {
        double left = (g_reconcile_term ? g_reconcile_term + 1.0 : g_reconcile_started + 5.0) - mono();
        if (timeout < 0 || left < timeout) timeout = left > 0 ? left : 0;
    }
    if (!n && timeout < 0) timeout = g_recheck;
    int ready = poll_wait(g_pfd, n, timeout);
    if (g_reconcile_pid > 0) {
        int rc = reap_reconcile();
        if (g_reconcile_pid <= 0 && g_restore_waiting) {
            g_reconcile_rc = rc;
            g_reconcile_done = 1;
            if (g_panel) g_panel->wake_retry = 0;
        }
    }
    if (ready <= 0) return 0;
    for (int i = 0; i < ndev; i++) {
        if (!g_pfd[i].revents) continue;
        int r = drain(&g_dev[i], 0);
        active |= r & 1;
        g_dev[i].dead = (r & 2) != 0;
    }
    short pending = events ? g_pfd[ndev].revents : 0;
    drop_dead();
    if (pending) handle_uevent(pending);
    return active || g_input_incomplete;
}

// ---- what must not be dimmed -------------------------------------------------

static char g_stat[4096];
static int32_t g_ppid[MAX_PPIDS];

struct proc_stat { const char *comm, *ppid; size_t comm_len, ppid_len; };

static int all_digits(const char *s) {
    if (!*s) return 0;
    for (; *s; s++)
        if (!is_digit(*s)) return 0;
    return 1;
}

// A pid string as the Python compares it: canonical decimal (no sign, no leading zero).
static int pid_of(const char *s, size_t n, int32_t *out) {
    int32_t v = 0;
    if (!n || n > 9 || (s[0] == '0' && n > 1)) return -1;
    for (size_t i = 0; i < n; i++) {
        if (!is_digit(s[i])) return -1;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 0;
}

static int str_is(const char *s, size_t n, const char *lit) { return strlen(lit) == n && !memcmp(s, lit, n); }

// /proc/PID/stat of a live process: comm = s[s.find('(')+1 : s.rfind(')')] and the
// fields after the last ')', so comm may contain spaces and parens.
// 0: unreadable, zombie (Z) or dead (X).
static int read_proc_stat(int dirfd, const char *pid, struct proc_stat *ps) {
    char rel[300];
    snprintf(rel, sizeof rel, "%s/stat", pid);
    ssize_t len = read_small(dirfd, rel, g_stat, sizeof g_stat);
    if (len < 0) return 0;
    const char *s = g_stat, *lp = memchr(s, '(', (size_t)len), *rp = memrchr(s, ')', (size_t)len);
    size_t a = lp ? (size_t)(lp - s) + 1 : 0, b = rp ? (size_t)(rp - s) : (len ? (size_t)len - 1 : 0);
    size_t f = rp ? (size_t)(rp - s) + 2 : 1;
    ps->comm = s + a;
    ps->comm_len = a < b ? b - a : 0;
    ps->ppid = NULL;
    ps->ppid_len = 0;
    const char *p = s + (f < (size_t)len ? f : (size_t)len), *end = s + len, *state = NULL;
    size_t state_len = 0;
    for (int field = 0; field < 2; field++) {
        while (p < end && py_space((unsigned char)*p)) p++;
        if (p >= end) break;
        const char *t = p;
        while (p < end && !py_space((unsigned char)*p)) p++;
        if (!field) { state = t; state_len = (size_t)(p - t); }
        else { ps->ppid = t; ps->ppid_len = (size_t)(p - t); }
    }
    return state && !str_is(state, state_len, "Z") && !str_is(state, state_len, "X");
}

static int in_list(const int32_t *list, int n, int32_t v) {
    for (int i = 0; i < n; i++)
        if (list[i] == v) return 1;
    return 0;
}

static posix_spawn_file_actions_t g_spawn_files;
static posix_spawnattr_t g_spawn_attr;

static void spawn_setup(void) {  // once, before the loop: posix_spawn then allocates nothing
    static int ready;
    sigset_t none, dfl;
    if (ready) return;
    ready = 1;
    posix_spawn_file_actions_init(&g_spawn_files);  // stdout and stderr to /dev/null
    posix_spawn_file_actions_addopen(&g_spawn_files, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_adddup2(&g_spawn_files, 1, 2);
    sigemptyset(&none);
    sigemptyset(&dfl);
    sigaddset(&dfl, SIGPIPE);
    sigaddset(&dfl, SIGXFSZ);
    posix_spawnattr_init(&g_spawn_attr);
    posix_spawnattr_setsigmask(&g_spawn_attr, &none);
    posix_spawnattr_setsigdefault(&g_spawn_attr, &dfl);
    posix_spawnattr_setpgroup(&g_spawn_attr, 0);
    posix_spawnattr_setflags(&g_spawn_attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
}

static pid_t g_activity_pid = -1;

static void reap_activity(void) {
    if (g_activity_pid <= 0) return;
    pid_t r = waitpid(g_activity_pid, NULL, WNOHANG);
    if (r > 0 || (r < 0 && errno == ECHILD)) g_activity_pid = -1;
}

// Both checks return 0 only when it is safe to dim. NULL also when stopping.
static const char *check_activity(char *const command[], const char *reason, int *interrupted) {
    if (g_activity_pid > 0) return "activity check unavailable";
    pid_t pid;
    int status = 0, pidfd = -1;
    spawn_setup();
    if (posix_spawnp(&pid, command[0], &g_spawn_files, &g_spawn_attr, command, environ) != 0)
        return "activity check unavailable";
#ifdef SYS_pidfd_open
    pidfd = (int)syscall(SYS_pidfd_open, pid, 0);  // readable once the child exits: no polling
#endif
    double end = mono() + g_check_timeout;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) {
            if (pidfd >= 0) close(pidfd);
            return "activity check unavailable";
        }
        double left = end - mono();
        if (left <= 0 || g_stop || (interrupted && *interrupted)) {
            kill(-pid, SIGKILL);
            g_activity_pid = pid;
            reap_activity();
            if (g_activity_pid > 0) {
                struct pollfd child = {pidfd, POLLIN, 0};
                poll_wait(&child, 1, 0.01);
                reap_activity();
            }
            if (pidfd >= 0) close(pidfd);
            return (g_stop || (interrupted && *interrupted)) ? NULL : "activity check unavailable";
        }
        struct pollfd p = {pidfd, POLLIN, 0};
        double timeout = pidfd >= 0 || left < 0.05 ? left : 0.05;
        if (interrupted) {
            if (wait_for_input(timeout, 1, pidfd) || !g_ndev) *interrupted = 1;
        } else {
            poll_wait(&p, pidfd >= 0 ? 1 : 0, timeout);
        }
    }
    if (pidfd >= 0) close(pidfd);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? NULL : reason;
}

// Why the panel must stay as it is, or NULL when only the menu is open.
static const char *busy(int *interrupted) {
    static const char *const browsers[] = {"firefox", "firefox-bin", "GeckoMain"};
    struct stat sb;
    int32_t launcher[MAX_LAUNCHERS];
    int nl = 0, nppid = 0, overflow = 0, child = 0;
    if (stat(g_miracast, &sb) == 0) return "Miracast casting";
    for (int pass = 0; pass < 2 && !child; pass++) {
        if (pass && !(overflow && nl)) break;
        int dfd = open(g_proc, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dfd < 0) fatal("cannot scan", g_proc, errno);
        struct dir_iter it = {.fd = dfd};
        for (const char *name; !child && (name = dir_next(&it));) {
            struct proc_stat ps;
            int32_t pid, ppid;
            if (!all_digits(name) || !read_proc_stat(dfd, name, &ps)) continue;
            if (!pass) {
                if (str_is(ps.comm, ps.comm_len, "claw-app-wait")) {
                    close(dfd);
                    return "program started from the launcher";
                }
                for (size_t i = 0; i < sizeof browsers / sizeof *browsers; i++)
                    if (str_is(ps.comm, ps.comm_len, browsers[i])) { close(dfd); return "browser"; }
                if (str_is(ps.comm, ps.comm_len, "claw-launcher") && pid_of(name, strlen(name), &pid) == 0) {
                    if (nl >= MAX_LAUNCHERS) { close(dfd); return "too many launchers"; }
                    launcher[nl++] = pid;
                }
            }
            if (!ps.ppid || pid_of(ps.ppid, ps.ppid_len, &ppid) < 0) continue;
            if (pass) child = in_list(launcher, nl, ppid);
            else if (nppid < MAX_PPIDS) g_ppid[nppid++] = ppid;
            else overflow = 1;
        }
        close(dfd);
        if (it.err) return "process scan incomplete";
        for (int i = 0; !pass && !child && i < nppid; i++) child = in_list(launcher, nl, g_ppid[i]);
    }
    if (child) return "program started from the launcher";
    const char *reason = check_activity(g_check_idle, "game or protected session", interrupted);
    if (reason || g_stop || (interrupted && *interrupted)) return reason;
    return check_activity(g_check_home, "Home is not the only window", interrupted);
}

// ---- panel and CPU -----------------------------------------------------------

static long long read_int(const char *dir, const char *file) {
    char path[PATH_MAX], buf[256];
    long long v;
    snprintf(path, sizeof path, "%s/%s", dir, file);
    ssize_t n = read_small(AT_FDCWD, path, buf, sizeof buf);
    if (n < 0) fatal("cannot read", path, errno);
    if (parse_int(buf, (size_t)n, &v) < 0) fatal("no integer in", path, 0);
    return v;
}

static long long brightness(void) { return read_int(g_backlight, "brightness"); }

static int set_brightness(long long value) {
    char path[PATH_MAX], buf[32];
    snprintf(path, sizeof path, "%s/brightness", g_backlight);
    int n = snprintf(buf, sizeof buf, "%lld\n", value);
    return write_small(AT_FDCWD, path, buf, (size_t)n);
}

// Keep the snapshot in recovery-file format: cpu:value,cpu:value,...
static void get_epp(char *out, size_t cap) {
    char rel[96], buf[128];
    int dfd = open(g_cpu, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    size_t used = 0;
    out[0] = 0;
    if (dfd < 0) return;
    for (int cpu = 0; cpu < 32; cpu++) {
        snprintf(rel, sizeof rel, "cpu%d/" EPP_FILE, cpu);
        ssize_t n = read_small(dfd, rel, buf, sizeof buf);
        if (n <= 0) continue;
        size_t len = (size_t)n;
        const char *s = strip(buf, &len);
        if (!len || len >= 32) continue;
        int written = snprintf(out + used, cap - used, "%s%d:%.*s", used ? "," : "", cpu, (int)len, s);
        if (written < 0 || (size_t)written >= cap - used) fatal("EPP snapshot too long", rel, 0);
        used += (size_t)written;
    }
    close(dfd);
}

static int set_epp(const char *snapshot, int dim) {
    char rel[96];
    int dfd = open(g_cpu, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -1;
    int rc = 0;
    const char *entry = snapshot;
    int legacy = !strchr(snapshot, ':');  // older records contain one shared value
    for (int cpu = 0; cpu < 32 && *entry; cpu++) {
        const char *value = entry;
        if (!legacy) {
            char *end;
            long id = strtol(entry, &end, 10);
            if (end == entry || *end != ':' || id < cpu || id >= 32) break;
            cpu = (int)id;
            value = end + 1;
        }
        size_t len = strcspn(value, ",");
        snprintf(rel, sizeof rel, "cpu%d/" EPP_FILE, cpu);
        if (len && faccessat(dfd, rel, F_OK, 0) == 0) {
            if (write_small(dfd, rel, dim ? "power" : value, dim ? 5 : len) < 0) rc = -1;
        } else if (len && errno != ENOENT) rc = -1;
        if (!legacy) entry = value + len + (value[len] == ',');
    }
    close(dfd);
    return rc;
}

static int reconcile_power(int if_stale) {
    if (g_reconcile_pid > 0) return reap_reconcile();
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        char *args[] = {"/usr/local/bin/claw-power-mode", "reconcile", "--nowait", if_stale ? "--if-stale" : NULL, NULL};
        if (g_waitmask && sigprocmask(SIG_SETMASK, g_waitmask, NULL) < 0) _exit(127);
        int fd = open("/dev/null", O_WRONLY);
        if (fd < 0 || dup2(fd, 1) < 0 || dup2(fd, 2) < 0) _exit(127);
        if (fd > 2) close(fd);
        execv(args[0], args);
        _exit(127);
    }
    g_reconcile_pid = pid;
    g_reconcile_started = mono();
    g_reconcile_term = 0;
#ifdef SYS_pidfd_open
    g_reconcile_fd = (int)syscall(SYS_pidfd_open, pid, 0);
#endif
    struct pollfd fds[] = {{g_reconcile_fd, POLLIN, 0}, {g_sigfd, POLLIN, 0}};
    if (g_reconcile_fd < 0) {
        double end = mono() + 0.2;
        while (!g_stop) {
            int rc = reap_reconcile();
            double left = end - mono();
            if (g_reconcile_pid <= 0 || left <= 0) return rc;
            poll_wait(NULL, 0, left < 0.01 ? left : 0.01);
        }
    } else if (!g_stop) {
        if (g_sigfd < 0) poll_wait(fds, 1, 0.2);
        else if (poll(fds, 2, 200) > 0 && (fds[1].revents & POLLIN)) {
            struct signalfd_siginfo info;
            if (read(g_sigfd, &info, sizeof info) == sizeof info) g_stop = info.ssi_signo;
        }
    }
    return reap_reconcile();
}

static int power_lock(void) {
    int fd = open("/run/claw-power-mode.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    return fd;
}

static int restore_epp(const char *snapshot) {
    if (!snapshot[0] || !strcmp(snapshot, "-")) return 0;
    struct stat st;
    if (g_restore_waiting) {
        int rc = g_reconcile_done ? g_reconcile_rc : reap_reconcile();
        if (g_reconcile_pid > 0) return -1;
        g_restore_waiting = g_reconcile_done = 0;
        if (rc != 0) return -1;
    } else if (stat("/run/claw-power-mode.pids", &st) == 0) {
        if (st.st_size > 0 && reconcile_power(0) != 0) {
            g_restore_waiting = g_reconcile_pid > 0;
            return -1;
        }
    } else if (errno != ENOENT) return -1;

    int lock = power_lock();
    if (lock < 0) return -1;
    int rc = -1;
    char mode[32];
    ssize_t n = read_small(AT_FDCWD, "/run/claw-power-mode.current", mode, sizeof mode);
    if (n >= 0) mode[strcspn(mode, "\r\n")] = 0;
    if (n < 0 ? errno == ENOENT : !strcmp(mode, "idle")) rc = set_epp(snapshot, 0);
    else if (n >= 0 && (!strcmp(mode, "game") || !strcmp(mode, "game-turbo"))) rc = 0;
    close(lock);
    return rc;
}

static long long dim_target(long long saved) {
    long long target = (long long)((double)saved * DIM_LEVEL);
    return target > 1 ? target : 1;
}

static long long floordiv(long long a, long long b) {  // Python //
    long long q = a / b;
    return a % b != 0 && (a < 0) != (b < 0) ? q - 1 : q;
}

__attribute__((format(printf, 2, 3))) static void panel_reset(struct panel *p, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    if (restore_epp(p->epp) != 0) {
        p->has_written = 0;
        p->wake_pending = 1;
        p->wake_retry = mono() + 1.0;
        return;
    }
    if (unlink(g_state) < 0 && errno != ENOENT) fatal("cannot remove", g_state, errno);
    log_msg("%s", msg);
    memset(p, 0, sizeof *p);
}

static void panel_wake(struct panel *p, const char *why) {
    char saved[24] = "None";
    if (p->has_saved) {
        long long now = brightness();
        if (p->has_written && now == p->written && access(g_miracast, F_OK) == 0) {
            p->wake_pending = 1;
            p->wake_retry = mono() + 1.0;
            return;
        }
        if (p->has_written && now == p->written && set_brightness(p->saved) < 0) {
            p->wake_pending = 1;
            p->wake_retry = mono() + 1.0;
            log_msg("cannot restore brightness: %s", strerror(errno));
            return;
        }
        snprintf(saved, sizeof saved, "%lld", p->saved);
    }
    panel_reset(p, "restored brightness %s (%s)", saved, why);
}

static void panel_forget(struct panel *p, const char *why) { panel_reset(p, "left brightness alone (%s)", why); }

static void save_panel(const struct panel *p, const char *progress) {
    char line[sizeof p->epp + 96], temporary[PATH_MAX];
    const char *epp = p->epp[0] ? p->epp : "-";
    int n = snprintf(line, sizeof line, "%lld %s %s\n", p->saved, epp, progress);
    if (snprintf(temporary, sizeof temporary, "%s.new", g_state) >= (int)sizeof temporary)
        fatal("path too long", g_state, 0);
    if (write_small(AT_FDCWD, temporary, line, (size_t)n) < 0 || rename(temporary, g_state) < 0)
        fatal("cannot save state", g_state, errno);
}

// Return 1 for input, -1 for a failed fade.
static int panel_dim(struct panel *p, int stage) {
    int previous = p->stage;
    if (!p->has_saved) {
        long long current = brightness();
        if (current == 0) return 0;  // panel already switched off by something else
        p->saved = current;
        p->has_saved = 1;
    }
    long long start = brightness();
    if (p->has_written && start != p->written) {
        panel_forget(p, "brightness changed by another program");
        return 0;
    }
    long long target = stage == 1 ? dim_target(p->saved) : 0;
    int lock = power_lock();
    if (lock >= 0) {
        char mode[32];
        if (read_small(AT_FDCWD, "/run/claw-power-mode.current", mode, sizeof mode) > 0)
            mode[strcspn(mode, "\r\n")] = 0;
        else mode[0] = 0;
        if (strcmp(mode, "idle")) { close(lock); lock = -1; }
        else if (!p->epp[0]) get_epp(p->epp, sizeof p->epp);
    }
    p->stage = stage;
    char initial[64];
    snprintf(initial, sizeof initial, "target=%lld", start);
    save_panel(p, initial);
    if (lock >= 0) {
        if (p->epp[0]) set_epp(p->epp, 1);
        close(lock);
    }
    for (int step = 1; step <= FADE_STEPS; step++) {
        if (brightness() != (step == 1 ? start : p->written)) {
            panel_forget(p, "brightness changed by another program");
            return 1;
        }
        long long next = start + floordiv((target - start) * step, FADE_STEPS);
        long long previous_step = step == 1 ? start : p->written;
        char progress[96];
        snprintf(progress, sizeof progress, "step=%lld,%lld", previous_step, next);
        save_panel(p, progress);
        if (set_brightness(next) < 0) {
            int saved_errno = errno;
            p->stage = previous;
            long long rollback = previous ? start : p->saved;
            char progress[96];
            snprintf(progress, sizeof progress, "step=%lld,%lld", p->written, rollback);
            save_panel(p, progress);
            if (!p->has_written || set_brightness(rollback) == 0) {
                p->written = rollback;
                if (!previous) panel_reset(p, "restored brightness after failed fade");
                else {
                    char final[64];
                    snprintf(final, sizeof final, "target=%lld", rollback);
                    save_panel(p, final);
                }
            } else {
                p->wake_pending = 1;
                p->wake_retry = mono() + 1.0;
            }
            errno = saved_errno;
            return -1;
        }
        p->written = next;
        p->has_written = 1;
        if (step == FADE_STEPS) {
            char final[64];
            snprintf(final, sizeof final, "target=%lld", next);
            save_panel(p, final);
        }
        if (wait_for_input(FADE_STEP, 1, -1) || (g_panel && !g_ndev)) return 1;
        if (g_stop) return 0;
    }
    log_msg("stage %d: brightness %lld -> %lld", stage, p->saved, target);
    return 0;
}

// Undo a dim left behind by a crash or power loss of this service.
static void recover(struct panel *panel) {
    char buf[4096], *tok[3];
    int nt = 0;
    ssize_t n = read_small(AT_FDCWD, g_state, buf, sizeof buf);
    if (n < 0) return;
    for (char *p = buf, *end = buf + n;;) {  // "<saved> <epp or -> [off|target=N|step=L,H]"
        while (p < end && py_space((unsigned char)*p)) p++;
        if (p >= end) break;
        if (nt == 3) return;
        tok[nt++] = p;
        while (p < end && !py_space((unsigned char)*p)) p++;
        if (p < end) *p++ = 0;
    }
    if (nt < 2) return;
    size_t len = strlen(tok[1]);
    if (len >= sizeof panel->epp) return;
    long long saved, target = 0, prev_step = 0, step_val = 0;
    if (parse_int(tok[0], strlen(tok[0]), &saved) < 0) fatal("no integer in", g_state, 0);
    if (nt == 2) target = dim_target(saved);
    else if (!strcmp(tok[2], "off")) target = 0;
    else if (!strncmp(tok[2], "target=", 7)) {
        if (parse_int(tok[2] + 7, strlen(tok[2] + 7), &target) < 0) return;
    } else if (!strncmp(tok[2], "step=", 5)) {
        char *s = tok[2] + 5, *sep = strchr(s, ',');
        if (!sep || parse_int(s, (size_t)(sep - s), &prev_step) < 0 ||
            parse_int(sep + 1, strlen(sep + 1), &step_val) < 0) return;
    } else return;
    memcpy(panel->epp, tok[1], len + 1);
    long long current = brightness();
    if (((nt == 3 && !strncmp(tok[2], "step=", 5)) &&
         (current == prev_step || current == step_val) && current < saved) ||
        ((nt < 3 || strncmp(tok[2], "step=", 5)) && current == target && current < saved)) {
        panel->saved = saved;
        panel->written = current;
        panel->has_saved = panel->has_written = 1;
        panel_wake(panel, "unclean stop");
        return;
    }
    panel_reset(panel, "recovered idle state after an unclean stop");
}

// ---- modes -------------------------------------------------------------------

static void watch(double seconds) {
    double end = mono() + seconds;
    rescan();
    while (mono() < end) {
        for (int i = 0; i < g_ndev; i++)
            g_pfd[i] = (struct pollfd){g_dev[i].dead ? -1 : g_dev[i].fd, POLLIN, 0};
        if (poll_wait(g_pfd, g_ndev, 0.5) <= 0) continue;
        for (int i = 0; i < g_ndev; i++)
            if (g_pfd[i].revents && (drain(&g_dev[i], 1) & 2)) g_dev[i].dead = 1;
    }
    const char *why = busy(NULL);
    log_msg("watched %d devices; busy: %s", g_ndev, why ? why : "None");
}

static void on_signal(int sig) { g_stop = sig; }

static const char *gfmt(char *buf, size_t cap, double v) {  // Python format(v, 'g')
    if (isnan(v)) snprintf(buf, cap, "nan");
    else snprintf(buf, cap, "%g", v);
    return buf;
}

static void check_power_mode(void) {
    struct stat st;
    if (stat("/run/claw-power-mode.pids", &st) != 0 || st.st_size <= 0) return;
    reconcile_power(1);
}

static int run_daemon(void) {
    static sigset_t waitmask;
    sigset_t block;
    struct sigaction sa;
    struct panel panel;
    char a[32], b[32];
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigprocmask(SIG_BLOCK, &block, &waitmask);  // delivered only inside ppoll: no lost wakeups
    sigdelset(&waitmask, SIGTERM);
    sigdelset(&waitmask, SIGINT);
    g_waitmask = &waitmask;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    g_sigfd = signalfd(-1, &block, SFD_CLOEXEC | SFD_NONBLOCK);
    memset(&panel, 0, sizeof panel);
    recover(&panel);
    spawn_setup();
    double last_input = mono(), next_check = 0.0, next_power = 0.0, retry_off = 0.0;
    log_msg("started: dim after %ss, low after %ss", gfmt(a, sizeof a, g_dim_after), gfmt(b, sizeof b, g_low_after));
    g_panel = &panel;
#ifndef CLAW_TEST
    double retry_events = 0;
#endif
    while (!g_stop) {
        reap_activity();
        double now = mono(), due = next_check;
        if (now >= next_power) {
            next_power = now + 5.0;
            if (!panel.wake_pending) check_power_mode();
            if (g_stop) break;
            now = mono();
        }
        if (g_events < 0 || !g_ndev || g_input_incomplete) {
#ifndef CLAW_TEST
            if (g_events < 0 && now >= retry_events) {
                g_events = hotplug_events();
                retry_events = now + 5.0;
            }
#endif
            rescan();
        }
        double power_wait = next_power - mono();
        if (power_wait <= 0) continue;
        if (panel.wake_pending) {
            double remaining = panel.wake_retry - now;
            if (remaining > power_wait) remaining = power_wait;
            if (remaining > 0) wait_for_input(remaining, 1, -1);
            if (mono() >= panel.wake_retry) panel_wake(&panel, "retry");
            last_input = mono();
            continue;
        }
        if (!g_ndev || g_input_incomplete) {
            if (panel.stage) panel_wake(&panel, "no usable input device");
            last_input = mono();
            if (panel.wake_pending) continue;
            wait_for_input(g_recheck < power_wait ? g_recheck : power_wait, 1, -1);
            continue;
        }
        if (panel.stage == 0) {
            double dim_at = last_input + g_dim_after;
            if (dim_at > due) due = dim_at;
        } else if (panel.stage == 1) {
            double off_at = last_input + g_low_after;
            if (off_at < retry_off) off_at = retry_off;
            if (off_at < due) due = off_at;
        }
        double timeout = due - now;
        if (!(timeout > 0.05)) timeout = 0.05;
        if (timeout > power_wait) timeout = power_wait;
        if (wait_for_input(timeout, 1, -1) || !g_ndev) {
            last_input = mono();
            next_check = 0;
            if (panel.stage) panel_wake(&panel, g_ndev ? "input" : "no usable input device");
            continue;
        }
        if (g_stop) break;
        now = mono();
        if (now >= next_power) continue;
        if (panel.stage) {
            long long current = brightness();
            if (!panel.has_written || current != panel.written) {
                panel_forget(&panel, "brightness changed by another program");
                last_input = now;
                continue;
            }
        }
        double idle = now - last_input;
        int want = idle >= g_low_after ? 2 : idle >= g_dim_after ? 1 : 0;
        if (!panel.stage && (!want || now < next_check)) continue;
        if (panel.stage && (want <= panel.stage || now < retry_off) && now < next_check) continue;
        next_check = now + g_recheck;
        int interrupted = 0;
        const char *reason = busy(&interrupted);
        if (g_stop) break;
        if (interrupted) {
            last_input = mono();
            next_check = 0;
            if (panel.stage) panel_wake(&panel, g_ndev ? "input" : "no usable input device");
            continue;
        }
        if (reason) {
            // A running game or browser counts as use; timers restart after it ends.
            last_input = now;
            if (panel.stage) panel_wake(&panel, reason);
            continue;
        }
        // Input can arrive while the activity checks are running.
        int wake = wait_for_input(0, 1, -1) || !g_ndev;
        if (!wake && want > panel.stage) wake = panel_dim(&panel, want);
        if (wake < 0 && panel.stage == 1) {
            retry_off = next_check = mono() + g_recheck;
            continue;
        }
        if (wake) {
            last_input = mono();
            next_check = 0;
            if (wake < 0) continue;
            if (panel.stage) panel_wake(&panel, g_ndev ? "input" : "no usable input device");
        }
    }
    for (int attempt = 0; attempt < 5 && (panel.stage || panel.wake_pending); ++attempt) {
        if (attempt) poll_wait(NULL, 0, 0.1);
        panel_wake(&panel, "service stopping");
    }
    reap_reconcile();
    if (g_sigfd >= 0) close(g_sigfd);
    g_panel = NULL;
    if (panel.stage || panel.wake_pending) {
        log_msg("failed to restore panel or CPU EPP after 5 shutdown attempts");
        return 1;
    }
    return 0;
}

static const char *env_path(const char *name, const char *fallback) {
    const char *v = getenv(name);
    return !v ? fallback : *v ? v : ".";  // Path('') is '.'
}

static double env_float(const char *name, double fallback) {
    const char *v = getenv(name);
    double d;
    if (!v) return fallback;
    if (parse_float(v, &d) < 0) {
        dprintf(2, "claw-idle-power: could not convert %s to float: '%s'\n", name, v);
        exit(1);
    }
    return d;
}

static void load_config(void) {
    g_state = env_path("CLAW_IDLE_STATE", "/run/claw-idle-power.state");
    g_proc = env_path("CLAW_IDLE_PROC_ROOT", "/proc");
    g_check_idle_cmd[1] = (char *)g_proc;
    g_backlight = env_path("CLAW_IDLE_BACKLIGHT", "/sys/class/backlight/intel_backlight");
    g_cpu = env_path("CLAW_IDLE_CPU", "/sys/devices/system/cpu");
    g_dim_after = env_float("CLAW_IDLE_DIM_AFTER", 60);
    g_low_after = env_float("CLAW_IDLE_LOW_AFTER", OFF_AFTER);
}

#ifndef CLAW_TEST
int main(int argc, char **argv) {
    load_config();
    signal(SIGPIPE, SIG_IGN);  // like the Python runtime; the check gets the default back
    signal(SIGCHLD, SIG_DFL);  // the check's exit status must be collectable
    if (argc > 1 && strcmp(argv[1], "--watch") == 0) {
        double seconds = 30;
        if (argc > 2 && parse_float(argv[2], &seconds) < 0) {
            dprintf(2, "claw-idle-power: could not convert string to float: '%s'\n", argv[2]);
            return 1;
        }
        watch(seconds);
        return 0;
    }
    g_events = hotplug_events();
    rescan();
    return run_daemon();
}
#endif
