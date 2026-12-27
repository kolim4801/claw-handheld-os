/*
 * claw-home-keyd - reset the handheld session when the left MSI Claw face key
 * is pressed.  C rewrite of claw-home-keyd.py with the same behaviour:
 *
 *  - watch the evdev device named exactly "AT Translated Set 2 keyboard"
 *    (first match in /dev/input/event* directory order, like glob.glob);
 *  - on a KEY_F16 press (value 1) run /usr/local/bin/claw-home-reset at most
 *    once per 5 s of CLOCK_MONOTONIC (last reset starts at 0, as in Python),
 *    blocking while it runs, killed with SIGKILL after 30 s;
 *  - while the keyboard is missing, wait for it; when reading fails (ENODEV
 *    on removal) log and wait again.
 *
 * Differences from the Python original:
 *  - waiting for the keyboard blocks on kernel uevents (NETLINK_KOBJECT_UEVENT,
 *    SUBSYSTEM=input, any action but remove) with a 2 s retry for late permissions;
 *  - "Session reset failed" is followed by the final line of the Python
 *    exception (e.g. "subprocess.CalledProcessError: ...") instead of the
 *    whole traceback;
 *  - if a freshly opened keyboard fails again within 1 s, the rescan waits 1 s
 *    (the Python would spin).
 *
 * Log lines go to stderr as "%Y-%m-%d %H:%M:%S,mmm message" (Python logging
 * with format "%(asctime)s %(message)s").
 * Overrides (tests, harmless runs): CLAW_DEV_INPUT_DIR (default /dev/input),
 * CLAW_HOME_RESET (default /usr/local/bin/claw-home-reset).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/netlink.h>

#define HK_KEYBOARD "AT Translated Set 2 keyboard"
#define HK_RESET_DEFAULT "/usr/local/bin/claw-home-reset"
#define HK_RESET_GAP_NS 5000000000LL
#define HK_RESET_TIMEOUT_MS 30000
#define HK_RESCAN_NS 2000000000LL
#define HK_QUICK_FAIL_NS 1000000000LL

/* ---- time ------------------------------------------------------------- */

static int64_t hk_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void hk_sleep_ns(int64_t ns)
{
    int64_t t = hk_now_ns() + ns;
    struct timespec ts = { .tv_sec = (time_t)(t / 1000000000LL),
                           .tv_nsec = (long)(t % 1000000000LL) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

static const char *hk_env(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

/* ---- bounded string building (Python-style messages) ------------------- */

typedef struct { char *s; size_t n, cap; } hk_str;

static void hk_add(hk_str *b, const char *s, size_t l)
{
    if (b->cap == 0 || b->n + 1 >= b->cap)
        return;
    if (l > b->cap - 1 - b->n)
        l = b->cap - 1 - b->n;
    memcpy(b->s + b->n, s, l);
    b->n += l;
    b->s[b->n] = '\0';
}

static void hk_adds(hk_str *b, const char *s) { hk_add(b, s, strlen(s)); }

__attribute__((format(printf, 2, 3)))
static void hk_addf(hk_str *b, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (m > 0)
        hk_add(b, t, (size_t)m < sizeof t ? (size_t)m : sizeof t - 1);
}

/* repr() of a str: quotes and escapes like CPython for ASCII text. */
static void hk_addrepr(hk_str *b, const char *s)
{
    char q = (strchr(s, '\'') && !strchr(s, '"')) ? '"' : '\'';
    hk_add(b, &q, 1);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '\\' || c == (unsigned char)q) { hk_add(b, "\\", 1); hk_add(b, (const char *)p, 1); }
        else if (c == '\n') hk_adds(b, "\\n");
        else if (c == '\r') hk_adds(b, "\\r");
        else if (c == '\t') hk_adds(b, "\\t");
        else if (c < 0x20 || c == 0x7f) hk_addf(b, "\\x%02x", c);
        else hk_add(b, (const char *)p, 1);
    }
    hk_add(b, &q, 1);
}

static void hk_addcmd(hk_str *b, char *const argv[])
{
    hk_adds(b, "[");
    for (int i = 0; argv[i]; i++) {
        if (i)
            hk_adds(b, ", ");
        hk_addrepr(b, argv[i]);
    }
    hk_adds(b, "]");
}

static const char *hk_errclass(int e)
{
    switch (e) {
    case ENOENT: return "FileNotFoundError";
    case EACCES: case EPERM: return "PermissionError";
    case EISDIR: return "IsADirectoryError";
    case ENOTDIR: return "NotADirectoryError";
    case ECHILD: return "ChildProcessError";
    default: return "OSError";
    }
}

static void hk_oserror(hk_str *b, int e, const char *path)
{
    hk_addf(b, "%s: [Errno %d] %s", hk_errclass(e), e, strerror(e));
    if (path) {
        hk_adds(b, ": ");
        hk_addrepr(b, path);
    }
}

/* ---- logging ----------------------------------------------------------- */

static size_t hk_timestamp(char *buf, size_t size)
{
    struct timespec ts;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    size_t n = strftime(buf, size, "%Y-%m-%d %H:%M:%S", &tm);
    int m = snprintf(buf + n, size - n, ",%03ld", ts.tv_nsec / 1000000L);
    if (m > 0)
        n += (size_t)m < size - n ? (size_t)m : size - n - 1;
    return n;
}

static void hk_write_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        p += w;
        n -= (size_t)w;
    }
}

__attribute__((format(printf, 1, 2)))
static void hk_log(const char *fmt, ...)
{
    char line[2048];
    size_t n = hk_timestamp(line, sizeof line);
    line[n++] = ' ';
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
    va_end(ap);
    if (m < 0)
        m = 0;
    if ((size_t)m > sizeof line - n - 2)
        m = (int)(sizeof line - n - 2);
    n += (size_t)m;
    line[n++] = '\n';
    hk_write_all(STDERR_FILENO, line, n);
}

/* ---- key handling (pure) ------------------------------------------------ */

static int hk_is_home_press(const struct input_event *ev)
{
    return ev->type == EV_KEY && ev->code == KEY_F16 && ev->value == 1;
}

/* Python: if now - last_reset < LAST_RESET_GAP: continue; last_reset = now */
static int hk_debounce(int64_t *last_reset_ns, int64_t now_ns)
{
    if (now_ns - *last_reset_ns < HK_RESET_GAP_NS)
        return 0;
    *last_reset_ns = now_ns;
    return 1;
}

/* ---- uevents ------------------------------------------------------------ */

/* True if one NUL-separated field equals `field` (Python: field in msg.split(b"\0")). */
static int hk_uevent_has(const char *msg, size_t len, const char *field)
{
    size_t flen = strlen(field);
    const char *p = msg, *end = msg + len;
    while (p <= end) {
        const char *z = memchr(p, '\0', (size_t)(end - p));
        size_t seg = z ? (size_t)(z - p) : (size_t)(end - p);
        if (seg == flen && memcmp(p, field, flen) == 0)
            return 1;
        if (!z)
            break;
        p = z + 1;
    }
    return 0;
}

static int hk_uevent_wants_rescan(const char *msg, size_t len)
{
    return hk_uevent_has(msg, len, "SUBSYSTEM=input") &&
           !hk_uevent_has(msg, len, "ACTION=remove");
}

static int hk_uevent_open(void)
{
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                    NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;
    struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_pid = 0, .nl_groups = 1 };
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Read all queued uevents: 1 = rescan, 0 = nothing relevant, -1 = socket broken. */
static int hk_uevent_drain(int fd)
{
    static char buf[65536];
    int hit = 0;
    for (int i = 0; i < 1024; i++) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) { /* overflow: events were lost */
                hit = 1;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return hit;
            return -1;
        }
        if (hk_uevent_wants_rescan(buf, (size_t)n))
            hit = 1;
    }
    return hit;
}

static void hk_wait_hotplug(int *nl)
{
    if (*nl < 0) {
        hk_sleep_ns(HK_RESCAN_NS);
        return;
    }
    int64_t deadline = hk_now_ns() + HK_RESCAN_NS;
    for (;;) {
        struct pollfd p = { .fd = *nl, .events = POLLIN };
        int64_t left = deadline - hk_now_ns();
        if (left <= 0)
            return;
        int r = poll(&p, 1, (int)((left + 999999) / 1000000));
        if (r == 0)
            return;
        if (r < 0 && errno == EINTR)
            continue;
        int d = r < 0 ? -1 : hk_uevent_drain(*nl);
        if (d < 0) {
            close(*nl);
            *nl = -1;
            return;
        }
        if (d > 0)
            return;
    }
}

/* ---- keyboard ----------------------------------------------------------- */

static int hk_find_keyboard(const char *dir, char *path, size_t size)
{
    static char buf[8192] __attribute__((aligned(8)));
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return -1;
    int found = -1;
    while (found < 0) {
        ssize_t n = getdents64(dfd, buf, sizeof buf);
        if (n <= 0)
            break;
        for (ssize_t off = 0; off < n && found < 0;) {
            struct dirent64 *d = (struct dirent64 *)(void *)(buf + off);
            off += d->d_reclen;
            if (strncmp(d->d_name, "event", 5) != 0)
                continue;
            int fd = openat(dfd, d->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0)
                continue;
            char name[256];
            int r = ioctl(fd, EVIOCGNAME(sizeof name), name);
            if (r > 0) {
                name[(size_t)r < sizeof name ? (size_t)r : sizeof name - 1] = '\0';
                if (strcmp(name, HK_KEYBOARD) == 0) {
                    int w = snprintf(path, size, "%s/%s", dir, d->d_name);
                    if (w > 0 && (size_t)w < size) {
                        found = fd;
                        break;
                    }
                }
            }
            close(fd);
        }
    }
    close(dfd);
    return found;
}

/* ---- reset command -------------------------------------------------------- */

/* Wait for pid at most timeout_ns; on expiry SIGKILL and reap (subprocess.run). */
static int hk_wait_child(pid_t pid, int64_t timeout_ns, int *status)
{
    int64_t deadline = hk_now_ns() + timeout_ns;
    int pfd = pidfd_open(pid, 0);
    int rc = 0;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid)
            break;
        if (r < 0 && errno != EINTR) {
            rc = errno;
            break;
        }
        int64_t left = deadline - hk_now_ns();
        if (left <= 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
            rc = ETIMEDOUT;
            break;
        }
        if (pfd >= 0) {
            struct pollfd p = { .fd = pfd, .events = POLLIN };
            poll(&p, 1, (int)((left + 999999) / 1000000));
        } else {
            hk_sleep_ns(left < 20000000LL ? left : 20000000LL);
        }
    }
    if (pfd >= 0)
        close(pfd);
    return rc;
}

/* subprocess.run([cmd], check=True, timeout=...): 0 on success, else -1 + message. */
static int hk_run(const char *cmd, int timeout_ms, char *err, size_t size)
{
    char *argv[] = { (char *)cmd, NULL };
    hk_str e = { err, 0, size };
    if (size)
        err[0] = '\0';
    pid_t pid;
    int rc = posix_spawnp(&pid, cmd, NULL, NULL, argv, environ);
    if (rc != 0) {
        hk_oserror(&e, rc, cmd);
        return -1;
    }
    int status = 0;
    rc = hk_wait_child(pid, (int64_t)timeout_ms * 1000000LL, &status);
    if (rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;
    if (rc == ETIMEDOUT) {
        hk_adds(&e, "subprocess.TimeoutExpired: Command '");
        hk_addcmd(&e, argv);
        hk_addf(&e, "' timed out after %g seconds", timeout_ms / 1000.0);
    } else if (rc != 0) {
        hk_oserror(&e, rc, NULL);
    } else {
        hk_adds(&e, "subprocess.CalledProcessError: Command '");
        hk_addcmd(&e, argv);
        if (WIFEXITED(status)) {
            hk_addf(&e, "' returned non-zero exit status %d.", WEXITSTATUS(status));
        } else {
            int sig = WTERMSIG(status);
            const char *abbrev = sigabbrev_np(sig);
            if (abbrev)
                hk_addf(&e, "' died with <Signals.SIG%s: %d>.", abbrev, sig);
            else
                hk_addf(&e, "' died with unknown signal %d.", sig);
        }
    }
    return -1;
}

/* Read the keyboard until it fails (device gone); returns when it does. */
static void hk_watch(int fd, const char *reset, int64_t *last_reset)
{
    struct input_event ev[64];
    for (;;) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (poll(&p, 1, -1) < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        ssize_t n = read(fd, ev, sizeof ev);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN && !(p.revents & (POLLERR | POLLHUP | POLLNVAL)))
                continue;
            return;
        }
        if (n == 0)
            return;
        size_t count = (size_t)n / sizeof ev[0];
        for (size_t i = 0; i < count; i++) {
            if (!hk_is_home_press(&ev[i]) || !hk_debounce(last_reset, hk_now_ns()))
                continue;
            hk_log("Left face key pressed; resetting user session");
            char err[1024];
            if (hk_run(reset, HK_RESET_TIMEOUT_MS, err, sizeof err) < 0)
                hk_log("Session reset failed\n%s", err);
        }
    }
}

#ifdef CLAW_TEST
#define HK_MAIN hk_main
#else
#define HK_MAIN main
#endif

int HK_MAIN(void)
{
    signal(SIGPIPE, SIG_IGN);
    const char *dir = hk_env("CLAW_DEV_INPUT_DIR", "/dev/input");
    const char *reset = hk_env("CLAW_HOME_RESET", HK_RESET_DEFAULT);
    static char path[PATH_MAX];
    int64_t last_reset = 0;

    signal(SIGCHLD, SIG_DFL); /* waitpid must see the reset command */
    for (;;) {
        int fd = hk_find_keyboard(dir, path, sizeof path);
        if (fd < 0) {
            /* Subscribe before the rescan so a keyboard added in between is seen. */
            int nl = hk_uevent_open();
            while ((fd = hk_find_keyboard(dir, path, sizeof path)) < 0)
                hk_wait_hotplug(&nl);
            if (nl >= 0)
                close(nl);
        }
        hk_log("Watching %s for the left face key (F16)", path);
        int64_t opened = hk_now_ns();
        hk_watch(fd, reset, &last_reset);
        hk_log("Keyboard disappeared; waiting for reconnection");
        close(fd);
        if (hk_now_ns() - opened < HK_QUICK_FAIL_NS)
            hk_sleep_ns(HK_QUICK_FAIL_NS);
    }
}
