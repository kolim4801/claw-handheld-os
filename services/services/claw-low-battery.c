/*
 * claw-low-battery - show one low-battery warning per discharge episode.
 * C rewrite of claw_low_battery.py (runs as claw from labwc autostart,
 * stdout appended to the session log).  Same check_once logic:
 *
 *  - read BAT1/capacity (int), ADP1/online (== "1"), BAT1/status (stripped);
 *  - capacity > 5, on mains, Charging or Full: remove the marker, done;
 *  - warn only with online "0", status "Discharging", and no marker;
 *  - under the marker lock, run
 *    notify-send --app-name=TERMINAL --urgency=critical
 *    --expire-time=10000 "LOW BATTERY · N%" "Connect power to keep playing."
 *    and write the marker only on success;
 *  - errors print "low-battery watcher: <Python-style message>";
 *  - between checks wait for a kernel uevent with SUBSYSTEM=power_supply or at
 *    most 60 s from the start of the wait (deadline-based).
 *
 * Differences from the Python original:
 *  - notify-send gets a 30 s timeout (SIGKILL, "timed out after 30 seconds"
 *    error, retried at the next check) instead of waiting forever;
 *  - all queued uevents are drained per wakeup, so a burst of power_supply
 *    events gives one check (on the newest sysfs state) instead of one each;
 *  - a netlink overflow (ENOBUFS) counts as a power event, and a broken socket
 *    falls back to plain 60 s sleeps, where the Python watcher would die;
 *  - integers beyond 64 bits and non-UTF-8 sysfs text are reported as
 *    "invalid literal" errors (Python: big ints / UnicodeDecodeError).
 *
 * Overrides (tests, harmless runs): CLAW_SYSFS_ROOT (default /sys),
 * CLAW_STATE_DIR (default /home/claw/.local/state/claw),
 * CLAW_NOTIFY_SEND (default notify-send, looked up in PATH).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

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
#include <sys/file.h>
#include <sys/pidfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>

#define LB_CHECK_NS (60LL * 1000000000LL)
#define LB_NOTIFY_TIMEOUT_MS 30000
#define LB_BODY "Connect power to keep playing."

/* ---- time ------------------------------------------------------------- */

static int64_t lb_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void lb_sleep_until(int64_t t)
{
    struct timespec ts = { .tv_sec = (time_t)(t / 1000000000LL),
                           .tv_nsec = (long)(t % 1000000000LL) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

static const char *lb_env(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

/* ---- bounded string building (Python-style messages) ------------------- */

typedef struct { char *s; size_t n, cap; } lb_str;

static void lb_add(lb_str *b, const char *s, size_t l)
{
    if (b->cap == 0 || b->n + 1 >= b->cap)
        return;
    if (l > b->cap - 1 - b->n)
        l = b->cap - 1 - b->n;
    memcpy(b->s + b->n, s, l);
    b->n += l;
    b->s[b->n] = '\0';
}

static void lb_adds(lb_str *b, const char *s) { lb_add(b, s, strlen(s)); }

__attribute__((format(printf, 2, 3)))
static void lb_addf(lb_str *b, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (m > 0)
        lb_add(b, t, (size_t)m < sizeof t ? (size_t)m : sizeof t - 1);
}

/* repr() of a str (length-aware): CPython quoting/escaping for ASCII text. */
static void lb_addrepr(lb_str *b, const char *s, size_t n)
{
    char q = (memchr(s, '\'', n) && !memchr(s, '"', n)) ? '"' : '\'';
    lb_add(b, &q, 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\' || c == (unsigned char)q) { lb_add(b, "\\", 1); lb_add(b, s + i, 1); }
        else if (c == '\n') lb_adds(b, "\\n");
        else if (c == '\r') lb_adds(b, "\\r");
        else if (c == '\t') lb_adds(b, "\\t");
        else if (c < 0x20 || c == 0x7f) lb_addf(b, "\\x%02x", c);
        else lb_add(b, s + i, 1);
    }
    lb_add(b, &q, 1);
}

/* str(OSError): "[Errno N] text", ": 'file'", " -> 'file2'". */
static void lb_oserror(lb_str *b, int e, const char *path, const char *path2)
{
    lb_addf(b, "[Errno %d] %s", e, strerror(e));
    if (path) {
        lb_adds(b, ": ");
        lb_addrepr(b, path, strlen(path));
        if (path2) {
            lb_adds(b, " -> ");
            lb_addrepr(b, path2, strlen(path2));
        }
    }
}

/* ---- text helpers --------------------------------------------------------- */

static int lb_isspace(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f);
}

static void lb_strip(const char **s, size_t *n)
{
    while (*n && lb_isspace((unsigned char)**s)) { (*s)++; (*n)--; }
    while (*n && lb_isspace((unsigned char)(*s)[*n - 1])) (*n)--;
}

static int lb_eq(const char *s, size_t n, const char *lit)
{
    return n == strlen(lit) && memcmp(s, lit, n) == 0;
}

/* int(text) for base 10: whitespace, sign, digits with single underscores. */
static int lb_parse_int(const char *s, size_t n, long long *out)
{
    lb_strip(&s, &n);
    size_t i = 0;
    int neg = 0;
    if (i < n && (s[i] == '+' || s[i] == '-'))
        neg = s[i++] == '-';
    if (i >= n || s[i] < '0' || s[i] > '9')
        return -1;
    long long v = 0;
    int underscore = 0;
    for (; i < n; i++) {
        if (s[i] == '_') {
            if (underscore)
                return -1;
            underscore = 1;
            continue;
        }
        if (s[i] < '0' || s[i] > '9')
            return -1;
        underscore = 0;
        int d = s[i] - '0';
        if (v > (LLONG_MAX - d) / 10)
            return -1;
        v = v * 10 + d;
    }
    if (underscore)
        return -1;
    *out = neg ? -v : v;
    return 0;
}

/* Path.read_text(): whole (bounded) file; returns length or -1 + OSError text. */
static int lb_read_text(const char *path, char *buf, size_t size, lb_str *err)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        lb_oserror(err, errno, path, NULL);
        return -1;
    }
    size_t n = 0;
    while (n < size - 1) {
        ssize_t r = read(fd, buf + n, size - 1 - n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            lb_oserror(err, e, NULL, NULL);
            return -1;
        }
        if (r == 0)
            break;
        n += (size_t)r;
    }
    close(fd);
    buf[n] = '\0';
    return (int)n;
}

/* Path.mkdir(parents=True, exist_ok=True) on a writable copy of the path. */
static int lb_mkdirs(char *path, lb_str *err)
{
    if (mkdir(path, 0777) == 0)
        return 0;
    int e = errno;
    if (e == ENOENT) {
        char *slash = strrchr(path, '/');
        if (slash && slash != path) {
            *slash = '\0';
            int r = lb_mkdirs(path, err);
            *slash = '/';
            if (r < 0)
                return -1;
        }
        if (mkdir(path, 0777) == 0)
            return 0;
        e = errno;
        if (e == ENOENT) {
            lb_oserror(err, e, path, NULL);
            return -1;
        }
    }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
        return 0;
    lb_oserror(err, e, path, NULL);
    return -1;
}

/* ---- check_once ------------------------------------------------------------ */

typedef struct {
    char capacity[PATH_MAX], status[PATH_MAX], online[PATH_MAX], marker[PATH_MAX];
} lb_paths;

typedef int (*lb_notify_fn)(long long percent, void *ctx, lb_str *err);

static int lb_join(char *out, const char *a, const char *b)
{
    int w = snprintf(out, PATH_MAX, "%s%s", a, b);
    return w > 0 && w < PATH_MAX ? 0 : -1;
}

static int lb_paths_init(lb_paths *p, const char *sysfs, const char *state_dir)
{
    return lb_join(p->capacity, sysfs, "/class/power_supply/BAT1/capacity") |
           lb_join(p->status, sysfs, "/class/power_supply/BAT1/status") |
           lb_join(p->online, sysfs, "/class/power_supply/ADP1/online") |
           lb_join(p->marker, state_dir, "/low-battery-warned");
}

static int lb_clear_marker(const lb_paths *p, lb_str *err)
{
    if (unlink(p->marker) == 0 || errno == ENOENT) return 0;
    lb_oserror(err, errno, p->marker, NULL);
    return -1;
}

/* One check; 0 = fine, -1 = error with the Python exception text in err. */
static int lb_check_locked(const lb_paths *p, lb_notify_fn notify, void *ctx,
                         char *errbuf, size_t errsize)
{
    lb_str err = { errbuf, 0, errsize };
    char buf[4096];
    const char *s;
    size_t n;
    int r;
    if (errsize)
        errbuf[0] = '\0';

    if ((r = lb_read_text(p->capacity, buf, sizeof buf, &err)) < 0)
        return -1;
    s = buf;
    n = (size_t)r;
    lb_strip(&s, &n);
    long long percent;
    if (lb_parse_int(s, n, &percent) < 0) {
        lb_adds(&err, "invalid literal for int() with base 10: ");
        lb_addrepr(&err, s, n);
        return -1;
    }

    if (percent > 5) return lb_clear_marker(p, &err);

    int offline = 0;
    lb_str ignored = {0};
    if ((r = lb_read_text(p->online, buf, sizeof buf, &ignored)) >= 0) {
        s = buf;
        n = (size_t)r;
        lb_strip(&s, &n);
        if (lb_eq(s, n, "1")) return lb_clear_marker(p, &err);
        offline = lb_eq(s, n, "0");
    }

    if ((r = lb_read_text(p->status, buf, sizeof buf, &ignored)) < 0)
        return 0;
    s = buf;
    n = (size_t)r;
    lb_strip(&s, &n);
    if (lb_eq(s, n, "Charging") || lb_eq(s, n, "Full"))
        return lb_clear_marker(p, &err);
    if (!offline || !lb_eq(s, n, "Discharging"))
        return 0;

    struct stat st;
    if (lstat(p->marker, &st) == 0) return 0;
    if (errno != ENOENT) {
        lb_oserror(&err, errno, p->marker, NULL);
        return -1;
    }
    if (notify(percent, ctx, &err) < 0) return -1;
    int fd = open(p->marker, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (errno == EEXIST) return 0;
        lb_oserror(&err, errno, p->marker, NULL);
        return -1;
    }
    char line[32];
    int len = snprintf(line, sizeof line, "%lld\n", percent);
    const char *w = line;
    while (len > 0) {
        ssize_t k = write(fd, w, (size_t)len);
        if (k <= 0) {
            if (k < 0 && errno == EINTR)
                continue;
            int e = k == 0 ? EIO : errno;
            close(fd);
            lb_oserror(&err, e, NULL, NULL);
            goto failed;
        }
        w += k;
        len -= (int)k;
    }
    if (close(fd) < 0) {
        lb_oserror(&err, errno, NULL, NULL);
        goto failed;
    }
    return 0;
failed:
    unlink(p->marker);
    return -1;
}

static int lb_check_once(const lb_paths *p, lb_notify_fn notify, void *ctx,
                         char *errbuf, size_t errsize)
{
    lb_str err = { errbuf, 0, errsize };
    char path[PATH_MAX];
    memcpy(path, p->marker, sizeof path);
    char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        *slash = '\0';
        if (lb_mkdirs(path, &err) < 0) return -1;
    }
    if (lb_join(path, p->marker, ".lock") < 0) {
        lb_oserror(&err, ENAMETOOLONG, p->marker, NULL);
        return -1;
    }
    int lock = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (lock < 0 || flock(lock, LOCK_EX) < 0) {
        lb_oserror(&err, errno, path, NULL);
        if (lock >= 0) close(lock);
        return -1;
    }
    int rc = lb_check_locked(p, notify, ctx, errbuf, errsize);
    close(lock);
    return rc;
}

/* ---- notify-send -------------------------------------------------------------- */

typedef struct { const char *cmd; int timeout_ms; } lb_notifier;
static int lb_reap_pending;

static int lb_wait_child(pid_t pid, int64_t timeout_ns, int *status)
{
    int64_t deadline = lb_now_ns() + timeout_ns;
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
        int64_t left = deadline - lb_now_ns();
        if (left <= 0) {
            if (rc == ETIMEDOUT) {
                lb_reap_pending = 1;
                break;
            }
            kill(pid, SIGKILL);
            rc = ETIMEDOUT;
            deadline = lb_now_ns() + 20000000LL;
            continue;
        }
        if (pfd >= 0) {
            struct pollfd p = { .fd = pfd, .events = POLLIN };
            poll(&p, 1, (int)((left + 999999) / 1000000));
        } else {
            lb_sleep_until(lb_now_ns() + (left < 20000000LL ? left : 20000000LL));
        }
    }
    if (pfd >= 0)
        close(pfd);
    return rc;
}

static void lb_addcmd(lb_str *b, char *const argv[])
{
    lb_adds(b, "[");
    for (int i = 0; argv[i]; i++) {
        if (i)
            lb_adds(b, ", ");
        lb_addrepr(b, argv[i], strlen(argv[i]));
    }
    lb_adds(b, "]");
}

/* subprocess.run([...notify-send...], check=True) with an enforced timeout. */
static int lb_notify_send(long long percent, void *ctx, lb_str *err)
{
    const lb_notifier *nt = ctx;
    char title[64];
    snprintf(title, sizeof title, "LOW BATTERY \xc2\xb7 %lld%%", percent);
    char *argv[] = { (char *)nt->cmd, "--app-name=TERMINAL", "--urgency=critical",
                     "--expire-time=10000", title, LB_BODY, NULL };
    pid_t pid;
    int rc = posix_spawnp(&pid, nt->cmd, NULL, NULL, argv, environ);
    if (rc != 0) {
        lb_oserror(err, rc, nt->cmd, NULL);
        return -1;
    }
    int status = 0;
    rc = lb_wait_child(pid, (int64_t)nt->timeout_ms * 1000000LL, &status);
    if (rc == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;
    if (rc != 0 && rc != ETIMEDOUT) {
        lb_oserror(err, rc, NULL, NULL);
        return -1;
    }
    lb_adds(err, "Command '");
    lb_addcmd(err, argv);
    if (rc == ETIMEDOUT) {
        lb_addf(err, "' timed out after %g seconds", nt->timeout_ms / 1000.0);
    } else if (WIFEXITED(status)) {
        lb_addf(err, "' returned non-zero exit status %d.", WEXITSTATUS(status));
    } else {
        int sig = WTERMSIG(status);
        const char *abbrev = sigabbrev_np(sig);
        if (abbrev)
            lb_addf(err, "' died with <Signals.SIG%s: %d>.", abbrev, sig);
        else
            lb_addf(err, "' died with unknown signal %d.", sig);
    }
    return -1;
}

/* ---- uevents ------------------------------------------------------------------ */

static int lb_uevent_has(const char *msg, size_t len, const char *field)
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

static int lb_uevent_open(void)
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

/* Drain queued uevents: 1 = power_supply event seen, 0 = none, -1 = socket broken. */
static int lb_drain(int fd)
{
    static char buf[65536];
    int hit = 0;
    for (int i = 0; i < 1024; i++) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) {
                hit = 1;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return hit;
            return -1;
        }
        if (lb_uevent_has(buf, (size_t)n, "SUBSYSTEM=power_supply"))
            hit = 1;
    }
    return hit;
}

/* Python wait(): deadline-based; returns on a power_supply uevent or timeout. */
static void lb_wait(int *nl, int64_t timeout_ns)
{
    int64_t deadline = lb_now_ns() + timeout_ns;
    for (;;) {
        int64_t left = deadline - lb_now_ns();
        if (left <= 0)
            return;
        if (*nl < 0) {
            lb_sleep_until(deadline);
            return;
        }
        struct pollfd p = { .fd = *nl, .events = POLLIN };
        int r = poll(&p, 1, (int)((left + 999999) / 1000000));
        if (r < 0 && errno == EINTR)
            continue;
        if (r == 0)
            return;
        int d = r < 0 ? -1 : lb_drain(*nl);
        if (d < 0) {
            close(*nl);
            *nl = -1;
            continue;
        }
        if (d > 0)
            return;
    }
}

#ifdef CLAW_TEST
#define LB_MAIN lb_main
#else
#define LB_MAIN main
#endif

int LB_MAIN(void)
{
    static char outbuf[4096];
    static lb_paths paths;
    setvbuf(stdout, outbuf, _IOLBF, sizeof outbuf);
    signal(SIGCHLD, SIG_DFL);
    if (lb_paths_init(&paths, lb_env("CLAW_SYSFS_ROOT", "/sys"),
                      lb_env("CLAW_STATE_DIR", "/home/claw/.local/state/claw")) < 0) {
        fputs("low-battery watcher: path too long\n", stderr);
        return 1;
    }
    lb_notifier notifier = { lb_env("CLAW_NOTIFY_SEND", "notify-send"), LB_NOTIFY_TIMEOUT_MS };
    int nl = lb_uevent_open();
    for (;;) {
        char err[2048];
        if (lb_reap_pending) {
            pid_t r;
            do r = waitpid(-1, NULL, WNOHANG); while (r > 0);
            if (r < 0 && errno == ECHILD) lb_reap_pending = 0;
        }
        if (lb_check_once(&paths, lb_notify_send, &notifier, err, sizeof err) < 0)
            printf("low-battery watcher: %s\n", err);
        lb_wait(&nl, LB_CHECK_NS);
    }
}
