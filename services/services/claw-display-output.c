/*
 * claw-display-output - switch the MSI Claw to a wired projector and safely
 * recover the handheld display.  C17 port of the former Python tool:
 *
 *   claw-display-output external  first wired output on (1080p60 when possible),
 *                                 handheld panel off, HDMI audio routed
 *   claw-display-output restore   handheld panel on, wired outputs off, audio back
 *   claw-display-output status    JSON list of outputs (same fields and format the
 *                                 Python printed from `wlr-randr --json`)
 *   claw-display-output eden      one Eden fullscreen repair pass (xdotool)
 *   claw-display-output guard     resident guard (runit service claw-display-guard);
 *                                 plug and play: runs `external` when a wired
 *                                 display is plugged in, `restore` once it is gone
 *
 * Outputs are read from plain `wlr-randr` text (wlr-randr 0.5 prints the same
 * information there as with --json).  All subprocesses are started with
 * posix_spawn (argv arrays, no shell) with the Python's timeouts enforced by
 * killing the child's process group.  The guard sleeps on a kobject-uevent
 * netlink socket plus an inotify watch on the screencast log and allocates
 * nothing per check (fixed buffers, pre-built spawn attributes).
 *
 * Environment:
 *   CLAW_DRY_RUN=1    print every state-changing command and file write instead
 *                     of performing it; read-only queries (wlr-randr listing,
 *                     pactl list/get, xdotool queries, wlr-randr --dryrun) still run
 *   CLAW_GUARD_SYSFS  sysfs root for the Wi-Fi Direct check (default /sys)
 *   CLAW_GUARD_PROC   procfs root for the Eden check (default /proc)
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-display-output claw-display-output.c
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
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
#include <sys/pidfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define USAGE "usage: claw-display-output external|restore|guard|status|eden"
#define INTERNAL_OUTPUT "eDP-1"
#define HDMI_SINK "alsa_output.pci-0000_00_1f.3-platform-skl_hda_dsp_generic.HiFi__HDMI1__sink"
#define MIRACAST_SINK_MARK "gnome_network_displays_"
#define EDEN_GAME_WINDOW_PATTERN "^Eden [|] v[^|]+[|][^|]+[|]"
#define EDEN_CMDLINE_MARK "/opt/eden/"
#define SCREENCAST_LOG_NAME "screencast.log"
#define SETTLE_MS 15000 /* keep checking this long after a hotplug or cast change */
#define BUSY_POLL_MS 2000

struct paths {
    const char *audio_helper;      /* claw-audio-output */
    const char *saved_audio;       /* sink used before a Miracast cast */
    const char *audio_mode;        /* Miracast audio active marker */
    const char *validated_mode;    /* adapter validated for 1920x1080@60 custom mode */
    const char *hdmi_edid_helper;  /* claw-hdmi-edid (run through sudo -n) */
    const char *hdmi_edid_marker;  /* EDID override active marker */
    const char *hdmi_eld;          /* HDMI ELD of the projector */
    const char *saved_hdmi;        /* sink used before wired HDMI */
    const char *screencast_dir;    /* directory of screencast.log */
    const char *sysfs;             /* sysfs root */
    const char *proc;              /* procfs root */
};

static struct paths P = {
    .audio_helper = "/home/claw/.local/bin/claw-audio-output",
    .saved_audio = "/run/user/1000/claw-audio-before-miracast",
    .audio_mode = "/run/user/1000/claw-miracast-audio-active",
    .validated_mode = "/home/claw/.config/claw/hdmi-1080p60-validated",
    .hdmi_edid_helper = "/usr/local/bin/claw-hdmi-edid",
    .hdmi_edid_marker = "/run/claw-hdmi-edid-active",
    .hdmi_eld = "/proc/asound/card0/eld#2.12",
    .saved_hdmi = "/run/user/1000/claw-audio-before-hdmi",
    .screencast_dir = "/home/claw/.local/state/claw",
    .sysfs = "/sys",
    .proc = "/proc",
};

/* ------------------------------------------------------------------ errors */

/* The Python distinguished exception classes: wait_for_wired_audio() retries
 * OSError/RuntimeError only, everything else aborts. */
enum err_kind { ERR_OS = 1, ERR_RUNTIME, ERR_VALUE, ERR_SUBPROCESS, ERR_STOP };

static char g_err[1024];
static enum err_kind g_err_kind;
static bool g_dry_run, g_guard_mode, g_stop;
static int g_sigfd = -1;

static int fail(enum err_kind kind, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int fail(enum err_kind kind, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
    g_err_kind = kind;
    return -1;
}

/* Python OSError text: "[Errno 2] No such file or directory: 'name'". */
static int fail_os(int err, const char *what)
{
    return fail(ERR_OS, "[Errno %d] %s: '%s'", err, strerror(err), what);
}

static void argv_repr(const char *const *argv, char *out, size_t cap)
{
    size_t n = 0;
    out[0] = '\0';
    for (int i = 0; argv[i] && n < cap; i++) {
        int w = snprintf(out + n, cap - n, "%s'%s'", i ? ", " : "[", argv[i]);
        if (w < 0)
            return;
        n += (size_t)w;
    }
    if (n < cap)
        snprintf(out + n, cap - n, "]");
}

static void glog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void glog(const char *fmt, ...)
{
    if (!g_guard_mode)
        return;
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

static void dry_print(const char *const *argv)
{
    fputs("dry-run:", stdout);
    for (int i = 0; argv[i]; i++)
        printf(" %s", argv[i]);
    putchar('\n');
    fflush(stdout);
}

/* ------------------------------------------------------- process runtime */

#define RUN_FAILED INT_MIN /* spawn error, timeout or stop request; g_err set */

enum run_mode {
    RUN_INHERIT, /* child shares our stdout/stderr */
    RUN_CAPTURE, /* stdout -> buffer, stderr -> /dev/null (capture_output=True) */
    RUN_QUIET,   /* stdout/stderr -> /dev/null (captured and ignored before) */
};

struct capture {
    char *buf;
    size_t cap; /* includes room for the terminating NUL */
    size_t len;
    bool truncated;
};

static int g_devnull = -1, g_capture_fd = -1;
static posix_spawnattr_t g_attr;
static posix_spawn_file_actions_t g_fa_inherit, g_fa_capture, g_fa_quiet;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, &ts) == EINTR) {
    }
}

/* One-time setup so that running a command later allocates nothing: the
 * capture pipe's write end is always dup'ed onto the reserved g_capture_fd,
 * which the pre-built file actions map to the child's stdout. */
static int runtime_init(void)
{
    static bool ready;
    if (ready)
        return 0;
    int fd;
    for (;;) { /* make sure 0..2 are open before reserving descriptors */
        fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd < 0)
            return -1;
        if (fd > 2)
            break;
        fcntl(fd, F_SETFD, 0);
    }
    g_devnull = fd;
    g_capture_fd = fcntl(g_devnull, F_DUPFD_CLOEXEC, 3);
    if (g_capture_fd < 0)
        return -1;
    signal(SIGPIPE, SIG_IGN);

    sigset_t none, dflt;
    sigemptyset(&none);
    sigemptyset(&dflt);
    sigaddset(&dflt, SIGPIPE);
    sigaddset(&dflt, SIGXFSZ);
    posix_spawnattr_init(&g_attr);
    posix_spawnattr_setsigmask(&g_attr, &none);
    posix_spawnattr_setsigdefault(&g_attr, &dflt);
    posix_spawnattr_setpgroup(&g_attr, 0);
    posix_spawnattr_setflags(&g_attr, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF |
                                          POSIX_SPAWN_SETPGROUP);
    /* children get only 0..2, like subprocess' close_fds=True */
    posix_spawn_file_actions_init(&g_fa_inherit);
    posix_spawn_file_actions_addclosefrom_np(&g_fa_inherit, 3);
    posix_spawn_file_actions_init(&g_fa_capture);
    posix_spawn_file_actions_adddup2(&g_fa_capture, g_capture_fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&g_fa_capture, g_devnull, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&g_fa_capture, 3);
    posix_spawn_file_actions_init(&g_fa_quiet);
    posix_spawn_file_actions_adddup2(&g_fa_quiet, g_devnull, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&g_fa_quiet, g_devnull, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&g_fa_quiet, 3);
    ready = true;
    return 0;
}

/* SIGTERM/SIGINT arrive through the guard's signalfd. */
static bool drain_signals(void)
{
    struct signalfd_siginfo si;
    while (g_sigfd >= 0 && read(g_sigfd, &si, sizeof si) == (ssize_t)sizeof si)
        if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
            g_stop = true;
    return g_stop;
}

/* Run argv (PATH lookup) with envp (NULL = our environment) and wait up to
 * timeout_s.  Returns the exit status, -signal when killed by a signal, or
 * RUN_FAILED.  On timeout the child's process group is SIGKILLed.  A stop
 * request (guard SIGTERM) abandons the child, as the Python's death did. */
static int run(const char *const *argv, char *const *envp, int timeout_s, enum run_mode mode,
               struct capture *cap)
{
    int rd = -1;
    if (cap) {
        cap->len = 0;
        cap->truncated = false;
        cap->buf[0] = '\0';
    }
    if (mode == RUN_CAPTURE) {
        int p[2];
        if (pipe2(p, O_CLOEXEC) < 0)
            return fail(ERR_OS, "[Errno %d] %s", errno, strerror(errno)), RUN_FAILED;
        if (dup3(p[1], g_capture_fd, O_CLOEXEC) < 0) {
            int err = errno;
            close(p[0]);
            close(p[1]);
            return fail(ERR_OS, "[Errno %d] %s", err, strerror(err)), RUN_FAILED;
        }
        close(p[1]);
        rd = p[0];
    }
    fflush(stdout);
    pid_t pid;
    int err = posix_spawnp(&pid, argv[0],
                           mode == RUN_CAPTURE ? &g_fa_capture
                           : mode == RUN_QUIET ? &g_fa_quiet
                                               : &g_fa_inherit,
                           &g_attr, (char *const *)argv, envp ? envp : environ);
    if (mode == RUN_CAPTURE)
        dup3(g_devnull, g_capture_fd, O_CLOEXEC); /* drop our copy of the write end */
    if (err) {
        if (rd >= 0)
            close(rd);
        fail_os(err, argv[0]);
        return RUN_FAILED;
    }
    int pidfd = pidfd_open(pid, 0);
    if (pidfd < 0) {
        err = errno;
        kill(-pid, SIGKILL);
        waitpid(pid, NULL, 0);
        if (rd >= 0)
            close(rd);
        fail(ERR_OS, "[Errno %d] %s", err, strerror(err));
        return RUN_FAILED;
    }

    long long deadline = now_ms() + timeout_s * 1000LL;
    bool exited = false;
    int status = 0;
    while (!exited || rd >= 0) {
        struct pollfd fds[3];
        int n = 0, ipid = -1, ipipe = -1, isig = -1;
        if (!exited) {
            fds[n] = (struct pollfd){.fd = pidfd, .events = POLLIN};
            ipid = n++;
        }
        if (rd >= 0) {
            fds[n] = (struct pollfd){.fd = rd, .events = POLLIN};
            ipipe = n++;
        }
        if (g_sigfd >= 0) {
            fds[n] = (struct pollfd){.fd = g_sigfd, .events = POLLIN};
            isig = n++;
        }
        long long left = deadline - now_ms();
        int ready = left > 0 ? poll(fds, (nfds_t)n, (int)(left > INT_MAX ? INT_MAX : left)) : 0;
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0) {
            kill(-pid, SIGKILL); /* also reaches grandchildren holding the pipe */
            if (!exited)
                waitpid(pid, NULL, 0);
            if (rd >= 0)
                close(rd);
            close(pidfd);
            char cmd[512];
            argv_repr(argv, cmd, sizeof cmd);
            fail(ERR_SUBPROCESS, "Command '%s' timed out after %d seconds", cmd, timeout_s);
            return RUN_FAILED;
        }
        if (isig >= 0 && fds[isig].revents && drain_signals()) {
            if (rd >= 0)
                close(rd);
            close(pidfd);
            fail(ERR_STOP, "stopped");
            return RUN_FAILED;
        }
        if (ipipe >= 0 && fds[ipipe].revents) {
            char sink[4096];
            bool room = cap && cap->len + 1 < cap->cap;
            char *dst = room ? cap->buf + cap->len : sink;
            size_t space = room ? cap->cap - 1 - cap->len : sizeof sink;
            ssize_t got = read(rd, dst, space);
            if (got > 0) {
                if (room)
                    cap->len += (size_t)got;
                else if (cap)
                    cap->truncated = true;
            } else if (got == 0 || errno != EINTR) {
                close(rd);
                rd = -1;
            }
        }
        if (ipid >= 0 && fds[ipid].revents && waitpid(pid, &status, WNOHANG) == pid)
            exited = true;
    }
    close(pidfd);
    if (cap)
        cap->buf[cap->len] = '\0';
    return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
}

static int called_process_error(const char *const *argv, int rc)
{
    char cmd[512];
    argv_repr(argv, cmd, sizeof cmd);
    if (rc < 0) {
        const char *abbrev = sigabbrev_np(-rc);
        return fail(ERR_SUBPROCESS, "Command '%s' died with <Signals.SIG%s: %d>.", cmd,
                    abbrev ? abbrev : "?", -rc);
    }
    return fail(ERR_SUBPROCESS, "Command '%s' returned non-zero exit status %d.", cmd, rc);
}

/* subprocess.run(..., check=True) */
static int run_checked(const char *const *argv, int timeout_s, enum run_mode mode, struct capture *cap)
{
    int rc = run(argv, NULL, timeout_s, mode, cap);
    if (rc == RUN_FAILED)
        return -1;
    return rc ? called_process_error(argv, rc) : 0;
}

/* A state-changing command: printed instead of run under CLAW_DRY_RUN. */
static int action(const char *const *argv, int timeout_s, enum run_mode mode)
{
    if (g_dry_run) {
        dry_print(argv);
        return 0;
    }
    return run_checked(argv, timeout_s, mode, NULL);
}

/* ----------------------------------------------------------- file helpers */

static bool py_isspace(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f);
}

static char *py_strip(char *s)
{
    while (py_isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n && py_isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
    return s;
}

static bool path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* Path.read_text(); *truncated is set when the file did not fit in buf. */
static int read_text(const char *path, char *buf, size_t cap, bool *truncated)
{
    char sink[1024];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return fail_os(errno, path);
    size_t len = 0;
    *truncated = false;
    for (;;) {
        bool room = len + 1 < cap;
        ssize_t n = read(fd, room ? buf + len : sink, room ? cap - 1 - len : sizeof sink);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int err = errno;
            close(fd);
            return fail_os(err, path);
        }
        if (n == 0)
            break;
        if (room)
            len += (size_t)n;
        else
            *truncated = true;
    }
    close(fd);
    buf[len] = '\0';
    return 0;
}

static int write_text(const char *path, const char *text)
{
    if (g_dry_run) {
        printf("dry-run: write %s: %s", path, text);
        fflush(stdout);
        return 0;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0)
        return fail_os(errno, path);
    size_t len = strlen(text), off = 0;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int err = errno;
            close(fd);
            return fail_os(err, path);
        }
        off += (size_t)n;
    }
    if (close(fd) < 0)
        return fail_os(errno, path);
    return 0;
}

/* Path.unlink(missing_ok=True) */
static int unlink_missing_ok(const char *path)
{
    if (g_dry_run) {
        if (path_exists(path))
            printf("dry-run: unlink %s\n", path);
        fflush(stdout);
        return 0;
    }
    if (unlink(path) < 0 && errno != ENOENT)
        return fail_os(errno, path);
    return 0;
}

/* openat(dirfd, rel) and read at most cap-1 bytes; -1 on any error. */
static ssize_t read_small_at(int dirfd, const char *rel, char *buf, size_t cap)
{
    int fd = openat(dirfd, rel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n;
    do
        n = read(fd, buf, cap - 1);
    while (n < 0 && errno == EINTR);
    close(fd);
    buf[n > 0 ? n : 0] = '\0';
    return n;
}

/* --------------------------------------------------------- wlr-randr text */

#define MAX_HEADS 8
#define MAX_MODES 256

struct mode {
    int width, height;
    const char *refresh; /* "%f" text from wlr-randr, NULL when not reported (0) */
    double hz;
    bool preferred, current;
};

struct head {
    const char *name, *description, *make, *model, *serial; /* NULL = null */
    int phys_w, phys_h;
    bool enabled;
    struct mode *modes;
    int nmodes;
    int x, y;
    const char *transform, *scale; /* enabled heads only */
    int adaptive_sync;             /* 1, 0, -1 = not reported (null) */
};

struct outputs {
    int n, nmodes;
    struct head heads[MAX_HEADS];
    struct mode modes[MAX_MODES];
};

static const char *after(const char *line, const char *prefix)
{
    size_t n = strlen(prefix);
    return strncmp(line, prefix, n) == 0 ? line + n : NULL;
}

static int bad_line(const char *line)
{
    return fail(ERR_VALUE, "unexpected wlr-randr output: %.80s", line);
}

/* "1920x1080 px, 60.000000 Hz (preferred, current)" */
static int parse_mode(struct outputs *o, struct head *h, char *s)
{
    if (o->nmodes == MAX_MODES)
        return fail(ERR_VALUE, "more than %d display modes", MAX_MODES);
    struct mode *m = &o->modes[o->nmodes];
    char *line = s, *e;
    long w = strtol(s, &e, 10);
    if (e == s || *e != 'x')
        return bad_line(line);
    s = e + 1;
    long ht = strtol(s, &e, 10);
    if (e == s || strncmp(e, " px", 3) != 0)
        return bad_line(line);
    s = e + 3;
    *m = (struct mode){.width = (int)w, .height = (int)ht};
    if (strncmp(s, ", ", 2) == 0) {
        char *hz = strstr(s + 2, " Hz");
        if (!hz)
            return bad_line(line);
        *hz = '\0';
        m->refresh = s + 2;
        m->hz = strtod(m->refresh, &e);
        if (e != hz || e == m->refresh)
            return bad_line(line);
        s = hz + 3;
    }
    if (s[0] == ' ' && s[1] == '(') {
        m->preferred = strstr(s, "preferred") != NULL;
        m->current = strstr(s, "current") != NULL;
    } else if (*s) {
        return bad_line(line);
    }
    o->nmodes++;
    h->nmodes++;
    return 0;
}

static int parse_detail(struct head *h, char *line)
{
    const char *v;
    if ((v = after(line, "  Make: ")))
        h->make = v;
    else if ((v = after(line, "  Model: ")))
        h->model = v;
    else if ((v = after(line, "  Serial: ")))
        h->serial = v;
    else if ((v = after(line, "  Physical size: "))) {
        if (sscanf(v, "%dx%d mm", &h->phys_w, &h->phys_h) != 2)
            return bad_line(line);
    } else if ((v = after(line, "  Enabled: "))) {
        if (strcmp(v, "yes") && strcmp(v, "no"))
            return bad_line(line);
        h->enabled = v[0] == 'y';
    } else if ((v = after(line, "  Position: "))) {
        if (sscanf(v, "%d,%d", &h->x, &h->y) != 2)
            return bad_line(line);
    } else if ((v = after(line, "  Transform: ")))
        h->transform = v;
    else if ((v = after(line, "  Scale: ")))
        h->scale = v;
    else if ((v = after(line, "  Adaptive Sync: "))) {
        if (strcmp(v, "enabled") && strcmp(v, "disabled"))
            return bad_line(line);
        h->adaptive_sync = v[0] == 'e';
    }
    /* "  Modes:" and unknown detail lines are ignored */
    return 0;
}

/* Parse wlr-randr's text output in place (strings point into text). */
static int parse_wlr_randr(char *text, size_t len, struct outputs *o)
{
    struct head *h = NULL;
    char *line = text, *end = text + len;
    o->n = o->nmodes = 0;
    text[len] = '\0';
    while (line < end) {
        char *nl = memchr(line, '\n', (size_t)(end - line));
        char *next = nl ? nl + 1 : end;
        if (nl)
            *nl = '\0';
        if (*line == '\0') {
        } else if (*line != ' ') { /* NAME "DESCRIPTION" */
            char *sp = strchr(line, ' ');
            size_t dl = sp && sp[1] == '"' ? strlen(sp + 2) : 0;
            if (!dl || sp[1 + dl] != '"')
                return bad_line(line);
            if (o->n == MAX_HEADS)
                return fail(ERR_VALUE, "more than %d outputs", MAX_HEADS);
            *sp = '\0';
            sp[1 + dl] = '\0';
            h = &o->heads[o->n++];
            *h = (struct head){.name = line, .description = sp + 2,
                               .modes = &o->modes[o->nmodes], .adaptive_sync = -1};
        } else if (!h) {
            return bad_line(line);
        } else if (strncmp(line, "    ", 4) == 0) {
            if (parse_mode(o, h, line + 4) < 0)
                return -1;
        } else if (parse_detail(h, line) < 0) {
            return -1;
        }
        line = next;
    }
    return 0;
}

static char g_randr_buf[65536];
static struct outputs g_outputs;

static int load_outputs(void)
{
    static const char *const argv[] = {"wlr-randr", NULL};
    struct capture c = {.buf = g_randr_buf, .cap = sizeof g_randr_buf};
    if (run_checked(argv, 5, RUN_CAPTURE, &c) < 0)
        return -1;
    if (c.truncated)
        return fail(ERR_VALUE, "wlr-randr output exceeds %zu bytes", sizeof g_randr_buf - 1);
    return parse_wlr_randr(g_randr_buf, c.len, &g_outputs);
}

/* --------------------------------------------- status: Python json.dumps */

static char g_json[1 << 18];
static unsigned g_json_len; /* always < sizeof g_json */
static bool g_json_full;

static void jraw(const char *s, size_t n)
{
    size_t room = sizeof g_json - 1 - (g_json_len % sizeof g_json);
    if (n > room) {
        g_json_full = true;
        return;
    }
    memcpy(g_json + g_json_len % sizeof g_json, s, n);
    g_json_len += (unsigned)n;
}

static void jputs(const char *s)
{
    jraw(s, strlen(s));
}

static void jint(int v)
{
    char b[16];
    jraw(b, (size_t)snprintf(b, sizeof b, "%d", v));
}

static void jkey(const char *key, bool first)
{
    if (!first)
        jputs(", ");
    jputs("\"");
    jputs(key);
    jputs("\": ");
}

static int utf8_decode(const unsigned char *p, uint32_t *cp)
{
    unsigned c = p[0];
    int n;
    uint32_t v, min;
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if (c >= 0xc2 && c <= 0xdf)
        n = 2, v = c & 0x1f, min = 0x80;
    else if (c >= 0xe0 && c <= 0xef)
        n = 3, v = c & 0x0f, min = 0x800;
    else if (c >= 0xf0 && c <= 0xf4)
        n = 4, v = c & 0x07, min = 0x10000;
    else
        return -1;
    for (int i = 1; i < n; i++) {
        if ((p[i] & 0xc0) != 0x80)
            return -1;
        v = (v << 6) | (p[i] & 0x3f);
    }
    if (v < min || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
        return -1;
    *cp = v;
    return n;
}

/* json.dumps(str) with ensure_ascii=True; NULL -> null. */
static int jstring(const char *s)
{
    if (!s) {
        jputs("null");
        return 0;
    }
    jputs("\"");
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        uint32_t cp;
        int n = utf8_decode(p, &cp);
        if (n < 0)
            return fail(ERR_VALUE, "'utf-8' codec can't decode wlr-randr output");
        p += n;
        char esc[32];
        switch (cp) {
        case '"': jputs("\\\""); break;
        case '\\': jputs("\\\\"); break;
        case '\b': jputs("\\b"); break;
        case '\f': jputs("\\f"); break;
        case '\n': jputs("\\n"); break;
        case '\r': jputs("\\r"); break;
        case '\t': jputs("\\t"); break;
        default:
            if (cp >= 0x20 && cp <= 0x7e) {
                char c = (char)cp;
                jraw(&c, 1);
            } else if (cp >= 0x10000) {
                uint32_t v = cp - 0x10000;
                snprintf(esc, sizeof esc, "\\u%04x\\u%04x", (unsigned)(0xd800 | (v >> 10)),
                         (unsigned)(0xdc00 | (v & 0x3ff)));
                jputs(esc);
            } else {
                snprintf(esc, sizeof esc, "\\u%04x", (unsigned)cp);
                jputs(esc);
            }
        }
    }
    jputs("\"");
    return 0;
}

/* repr(float(token)) for wlr-randr's "%f" numbers: drop trailing zeros but
 * keep one decimal ("1.000000" -> "1.0").  Exact for up to 15 significant
 * digits, which covers refresh rates and scales. */
static void jfloat(const char *tok)
{
    if (!tok) {
        jputs("0.0");
        return;
    }
    const char *dot = strchr(tok, '.');
    size_t n = strlen(tok);
    if (!dot || strpbrk(tok, "eEni")) {
        jputs(tok);
        return;
    }
    while (n > (size_t)(dot - tok) + 2 && tok[n - 1] == '0')
        n--;
    jraw(tok, n);
}

static int outputs_json(const struct outputs *o)
{
    g_json_len = 0;
    g_json_full = false;
    jputs("[");
    for (int i = 0; i < o->n; i++) {
        const struct head *h = &o->heads[i];
        jputs(i ? ", {" : "{");
        jkey("name", true);
        if (jstring(h->name) < 0)
            return -1;
        jkey("description", false);
        if (jstring(h->description) < 0)
            return -1;
        jkey("make", false);
        if (jstring(h->make) < 0)
            return -1;
        jkey("model", false);
        if (jstring(h->model) < 0)
            return -1;
        jkey("serial", false);
        if (jstring(h->serial) < 0)
            return -1;
        jkey("physical_size", false);
        jputs("{\"width\": ");
        jint(h->phys_w);
        jputs(", \"height\": ");
        jint(h->phys_h);
        jputs("}");
        jkey("enabled", false);
        jputs(h->enabled ? "true" : "false");
        jkey("modes", false);
        jputs("[");
        for (int j = 0; j < h->nmodes; j++) {
            const struct mode *m = &h->modes[j];
            jputs(j ? ", {\"width\": " : "{\"width\": ");
            jint(m->width);
            jputs(", \"height\": ");
            jint(m->height);
            jputs(", \"refresh\": ");
            jfloat(m->refresh);
            jputs(m->preferred ? ", \"preferred\": true" : ", \"preferred\": false");
            jputs(m->current ? ", \"current\": true}" : ", \"current\": false}");
        }
        jputs("]");
        if (h->enabled) {
            jkey("position", false);
            jputs("{\"x\": ");
            jint(h->x);
            jputs(", \"y\": ");
            jint(h->y);
            jputs("}");
            jkey("transform", false);
            if (jstring(h->transform) < 0)
                return -1;
            jkey("scale", false);
            jfloat(h->scale);
            jkey("adaptive_sync", false);
            jputs(h->adaptive_sync < 0 ? "null" : h->adaptive_sync ? "true" : "false");
        }
        jputs("}");
    }
    jputs("]");
    if (g_json_full)
        return fail(ERR_VALUE, "status JSON exceeds %zu bytes", sizeof g_json);
    return 0;
}

/* ------------------------------------------------------------------- pactl */

#define PACTL_TIMEOUT 4
#define MAX_SINKS 128
#define MAX_INPUTS 512

struct sink {
    const char *index, *name;
};

struct sinks {
    int n;
    struct sink s[MAX_SINKS];
};

static char g_sinks_buf[65536], g_inputs_buf[65536], g_default_buf[1024];
static struct sinks g_sinks;

static char *cut_field(char *s)
{
    char *tab = strchr(s, '\t');
    if (!tab)
        return NULL;
    *tab = '\0';
    return tab + 1;
}

static int for_each_line(char *text, int (*fn)(char *line, void *ctx), void *ctx)
{
    char *line = text;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        if (fn(line, ctx) < 0)
            return -1;
        line = nl ? nl + 1 : NULL;
    }
    return 0;
}

/* "index\tname\t..." -> {name: index}; a repeated name keeps its first slot. */
static int sink_row(char *line, void *ctx)
{
    struct sinks *out = ctx;
    char *name = cut_field(line);
    if (!name)
        return 0;
    cut_field(name);
    for (int i = 0; i < out->n; i++) {
        if (strcmp(out->s[i].name, name) == 0) {
            out->s[i].index = line;
            return 0;
        }
    }
    if (out->n == MAX_SINKS)
        return fail(ERR_VALUE, "more than %d audio sinks", MAX_SINKS);
    out->s[out->n++] = (struct sink){.index = line, .name = name};
    return 0;
}

static const char *sink_index(const struct sinks *s, const char *name)
{
    for (int i = 0; name && i < s->n; i++)
        if (strcmp(s->s[i].name, name) == 0)
            return s->s[i].index;
    return NULL;
}

static const char *first_sink_containing(const struct sinks *s, const char *needle)
{
    for (int i = 0; i < s->n; i++)
        if (strstr(s->s[i].name, needle))
            return s->s[i].name;
    return NULL;
}

static int capture_pactl(const char *const *argv, char *buf, size_t cap, char **out)
{
    struct capture c = {.buf = buf, .cap = cap};
    if (run_checked(argv, PACTL_TIMEOUT, RUN_CAPTURE, &c) < 0)
        return -1;
    if (c.truncated)
        return fail(ERR_VALUE, "pactl output exceeds %zu bytes", cap - 1);
    *out = py_strip(buf);
    return 0;
}

static int load_sinks(struct sinks *out)
{
    static const char *const argv[] = {"pactl", "list", "short", "sinks", NULL};
    char *text;
    if (capture_pactl(argv, g_sinks_buf, sizeof g_sinks_buf, &text) < 0)
        return -1;
    out->n = 0;
    return for_each_line(text, sink_row, out);
}

static int default_sink(char **out)
{
    static const char *const argv[] = {"pactl", "get-default-sink", NULL};
    return capture_pactl(argv, g_default_buf, sizeof g_default_buf, out);
}

struct input_rows {
    int n;
    const char *index[MAX_INPUTS], *sink[MAX_INPUTS];
};

static struct input_rows g_inputs;

static int input_row(char *line, void *ctx)
{
    struct input_rows *rows = ctx;
    char *sink = cut_field(line);
    if (!sink)
        return 0;
    cut_field(sink);
    if (rows->n == MAX_INPUTS)
        return fail(ERR_VALUE, "more than %d audio streams", MAX_INPUTS);
    rows->index[rows->n] = line;
    rows->sink[rows->n++] = sink;
    return 0;
}

/* move_audio(): every stream not on target_index goes to target. */
static int move_audio(const char *target, const char *target_index)
{
    static const char *const argv[] = {"pactl", "list", "short", "sink-inputs", NULL};
    char *text;
    if (capture_pactl(argv, g_inputs_buf, sizeof g_inputs_buf, &text) < 0)
        return -1;
    g_inputs.n = 0;
    if (for_each_line(text, input_row, &g_inputs) < 0)
        return -1;
    for (int i = 0; i < g_inputs.n; i++) {
        if (target_index && strcmp(g_inputs.sink[i], target_index) == 0)
            continue;
        const char *move[] = {"pactl", "move-sink-input", g_inputs.index[i], target, NULL};
        if (action(move, PACTL_TIMEOUT, RUN_QUIET) < 0)
            return -1;
    }
    return 0;
}

static int set_default_sink(const char *name)
{
    const char *argv[] = {"pactl", "set-default-sink", name, NULL};
    return action(argv, PACTL_TIMEOUT, RUN_QUIET);
}

static int route_wired_audio(void)
{
    char eld[16384];
    bool truncated;
    if (read_text(P.hdmi_eld, eld, sizeof eld, &truncated) < 0)
        return -1;
    if (!strstr(eld, "monitor_present\t\t1") || !strstr(eld, "eld_valid\t\t1") || !strstr(eld, "LPCM"))
        return fail(ERR_RUNTIME, "Projector did not establish a stereo HDMI audio link");
    if (load_sinks(&g_sinks) < 0)
        return -1;
    const char *target_index = sink_index(&g_sinks, HDMI_SINK);
    if (!target_index)
        return fail(ERR_RUNTIME, "The HDMI audio sink is not available");
    char *current;
    if (default_sink(&current) < 0)
        return -1;
    bool on_target = strcmp(current, HDMI_SINK) == 0;
    if (!path_exists(P.saved_hdmi)) {
        const char *previous = on_target ? first_sink_containing(&g_sinks, "Speaker") : current;
        if (previous && *previous) {
            char line[sizeof g_default_buf + 1];
            snprintf(line, sizeof line, "%s\n", previous);
            if (write_text(P.saved_hdmi, line) < 0)
                return -1;
        }
    }
    if (!on_target && set_default_sink(HDMI_SINK) < 0)
        return -1;
    return move_audio(HDMI_SINK, target_index);
}

static int restore_wired_audio(void)
{
    char *current;
    if (default_sink(&current) < 0)
        return -1;
    bool on_target = strcmp(current, HDMI_SINK) == 0;
    if (!path_exists(P.saved_hdmi) && !on_target)
        return 0;
    if (load_sinks(&g_sinks) < 0)
        return -1;
    char prev_buf[1024];
    const char *previous = NULL;
    if (path_exists(P.saved_hdmi)) {
        bool truncated;
        if (read_text(P.saved_hdmi, prev_buf, sizeof prev_buf, &truncated) < 0)
            return -1;
        previous = truncated ? "" : py_strip(prev_buf);
    }
    const char *destination = sink_index(&g_sinks, previous) ? previous
                                                             : first_sink_containing(&g_sinks, "Speaker");
    if (!destination)
        return fail(ERR_RUNTIME, "No handheld audio sink is available");
    if (on_target && (set_default_sink(destination) < 0 ||
                      move_audio(destination, sink_index(&g_sinks, destination)) < 0))
        return -1;
    return unlink_missing_ok(P.saved_hdmi);
}

static int wait_for_wired_audio(void)
{
    long long deadline = now_ms() + 4000;
    for (;;) {
        if (route_wired_audio() == 0)
            return 0;
        if ((g_err_kind != ERR_OS && g_err_kind != ERR_RUNTIME) || now_ms() >= deadline)
            return -1;
        sleep_ms(200);
    }
}

/* Any line of `pactl list short sinks` mentioning a cast sink? */
static int miracast_sink_present(void)
{
    static const char *const argv[] = {"pactl", "list", "short", "sinks", NULL};
    char *text;
    if (capture_pactl(argv, g_sinks_buf, sizeof g_sinks_buf, &text) < 0)
        return -1;
    return strstr(text, MIRACAST_SINK_MARK) != NULL;
}

/* ------------------------------------------------------------- /proc scan */

static char g_dents[16384] __attribute__((aligned(8)));

static bool all_digits(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++)
        if (*s < '0' || *s > '9')
            return false;
    return true;
}

/* Does the file contain `needle`?  Chunked, so any cmdline length works. */
static bool file_contains(int dirfd, const char *rel, const char *needle)
{
    char buf[4096];
    size_t nlen = strlen(needle), keep = 0;
    int fd = openat(dirfd, rel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool found = false;
    for (;;) {
        ssize_t n = read(fd, buf + keep, sizeof buf - keep);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        size_t len = keep + (size_t)n;
        if (memmem(buf, len, needle, nlen)) {
            found = true;
            break;
        }
        keep = len < nlen - 1 ? len : nlen - 1;
        memmove(buf, buf + len - keep, keep);
    }
    close(fd);
    return found;
}

/* Cheap /proc check, so X (and a lazily started Xwayland) is touched only
 * while Eden runs. */
static bool eden_running(void)
{
    int dfd = open(P.proc, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return false;
    bool found = false;
    while (!found) {
        ssize_t n = getdents64(dfd, g_dents, sizeof g_dents);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        for (ssize_t off = 0; off < n && !found;) {
            struct dirent64 *d = (struct dirent64 *)(g_dents + off);
            off += d->d_reclen;
            if (all_digits(d->d_name)) {
                char rel[NAME_MAX + 16];
                snprintf(rel, sizeof rel, "%s/cmdline", d->d_name);
                found = file_contains(dfd, rel, EDEN_CMDLINE_MARK);
            }
        }
    }
    close(dfd);
    return found;
}

/* ------------------------------------------------------ Eden fullscreen fix */

static struct {
    bool valid;
    char window[64];
    int current[4], wanted[4];
} g_last_eden; /* LAST_EDEN_ATTEMPT */

static char g_xdo_search[4096], g_xdo_display[1024], g_xdo_geometry[4096];
static char *g_xenv[512];

/* {**os.environ, "DISPLAY": os.environ.get("DISPLAY") or ":0"} */
static char *const *display_env(void)
{
    const char *display = getenv("DISPLAY");
    if (display && *display)
        return environ;
    size_t n = 0;
    for (char **e = environ; *e && n + 2 < sizeof g_xenv / sizeof *g_xenv; e++)
        if (strncmp(*e, "DISPLAY=", 8) != 0)
            g_xenv[n++] = *e;
    g_xenv[n++] = (char *)"DISPLAY=:0";
    g_xenv[n] = NULL;
    return g_xenv;
}

/* Python int(): optional surrounding whitespace and sign, digits only. */
static bool py_int(const char *s, int *out)
{
    char *e;
    while (py_isspace((unsigned char)*s))
        s++;
    errno = 0;
    long v = strtol(s, &e, 10);
    if (e == s || errno || v < INT_MIN || v > INT_MAX)
        return false;
    while (py_isspace((unsigned char)*e))
        e++;
    if (*e)
        return false;
    *out = (int)v;
    return true;
}

/* Last "KEY=value" line wins, like dict(); value is cut at end of line. */
static const char *shell_field(char *text, const char *key, char *out, size_t cap)
{
    const char *found = NULL;
    size_t klen = strlen(key);
    for (char *line = text; line && *line;) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len > klen && strncmp(line, key, klen) == 0 && line[klen] == '=') {
            size_t vlen = len - klen - 1;
            if (vlen >= cap)
                return NULL;
            memcpy(out, line + klen + 1, vlen);
            out[vlen] = '\0';
            found = out;
        }
        line = nl ? nl + 1 : NULL;
    }
    return found;
}

/* Repair Eden's X11 window after a Wayland output size change. */
static bool ensure_eden_fullscreen(void)
{
    if (!eden_running()) {
        g_last_eden.valid = false;
        return false;
    }
    char *const *env = display_env();
    struct capture search = {.buf = g_xdo_search, .cap = sizeof g_xdo_search};
    static const char *const search_argv[] = {"xdotool", "search", "--onlyvisible", "--name",
                                              EDEN_GAME_WINDOW_PATTERN, NULL};
    int rc = run(search_argv, env, 2, RUN_CAPTURE, &search);
    if (rc == RUN_FAILED)
        return false;
    bool blank = true;
    for (const char *c = g_xdo_search; *c && blank; c++)
        blank = py_isspace((unsigned char)*c);
    if (rc || blank) {
        g_last_eden.valid = false;
        return false;
    }
    char *nl = strchr(g_xdo_search, '\n'); /* splitlines()[0].strip() */
    if (nl)
        *nl = '\0';
    const char *first = py_strip(g_xdo_search);
    char window[64];
    if (strlen(first) >= sizeof window)
        return false;
    strcpy(window, first);

    struct capture display = {.buf = g_xdo_display, .cap = sizeof g_xdo_display};
    static const char *const display_argv[] = {"xdotool", "getdisplaygeometry", NULL};
    int drc = run(display_argv, env, 2, RUN_CAPTURE, &display);
    if (drc == RUN_FAILED)
        return false;
    struct capture geometry = {.buf = g_xdo_geometry, .cap = sizeof g_xdo_geometry};
    const char *geometry_argv[] = {"xdotool", "getwindowgeometry", "--shell", window, NULL};
    int grc = run(geometry_argv, env, 2, RUN_CAPTURE, &geometry);
    if (grc == RUN_FAILED || drc || grc)
        return false;

    int sw, sh, current[4];
    char *save, *tok1 = strtok_r(g_xdo_display, " \t\n\r\v\f", &save);
    char *tok2 = tok1 ? strtok_r(NULL, " \t\n\r\v\f", &save) : NULL;
    if (!tok2 || strtok_r(NULL, " \t\n\r\v\f", &save) || !py_int(tok1, &sw) || !py_int(tok2, &sh))
        return false;
    static const char *const keys[] = {"X", "Y", "WIDTH", "HEIGHT"};
    for (int i = 0; i < 4; i++) {
        char value[64];
        if (!shell_field(g_xdo_geometry, keys[i], value, sizeof value) || !py_int(value, &current[i]))
            return false;
    }
    int wanted[4] = {0, 0, sw, sh};
    if (memcmp(current, wanted, sizeof wanted) == 0) {
        g_last_eden.valid = false;
        return false;
    }
    if (g_last_eden.valid && strcmp(g_last_eden.window, window) == 0 &&
        memcmp(g_last_eden.current, current, sizeof current) == 0 &&
        memcmp(g_last_eden.wanted, wanted, sizeof wanted) == 0)
        return false;
    g_last_eden.valid = true;
    strcpy(g_last_eden.window, window);
    memcpy(g_last_eden.current, current, sizeof current);
    memcpy(g_last_eden.wanted, wanted, sizeof wanted);

    const char *key_argv[] = {"xdotool", "key", "--window", window, "F11", NULL};
    glog("eden: F11 to window %s (%dx%d+%d+%d, screen %dx%d)", window, current[2], current[3],
         current[0], current[1], sw, sh);
    if (g_dry_run) {
        dry_print(key_argv);
        return true;
    }
    return run(key_argv, env, 2, RUN_CAPTURE, &search) == 0;
}

/* ------------------------------------------------------- external/restore */

static const struct mode *best_mode(const struct mode *m, int n)
{
    const struct mode *best = NULL;
    if (n == 0)
        return NULL;
    for (int i = 0; i < n; i++)
        if (m[i].width == 1920 && m[i].height == 1080 && (!best || m[i].hz > best->hz))
            best = &m[i];
    if (best)
        return best;
    for (int i = 0; i < n; i++) {
        if (m[i].hz < 59 || m[i].width > 1920 || m[i].height > 1080)
            continue;
        long long area = (long long)m[i].width * m[i].height;
        long long best_area = best ? (long long)best->width * best->height : -1;
        if (!best || area > best_area || (area == best_area && m[i].hz > best->hz))
            best = &m[i];
    }
    if (best)
        return best;
    for (int i = 0; i < n; i++)
        if (m[i].preferred)
            return &m[i];
    return &m[0];
}

/* Use a native 1080p60 mode, or the mode tested with this EDID-less adapter. */
static int mode_option(const struct head *h, const char **flag, char *value, size_t vcap, char *res,
                       size_t rcap)
{
    for (int i = 0; i < h->nmodes; i++) {
        const struct mode *m = &h->modes[i];
        if (m->width == 1920 && m->height == 1080 && m->hz >= 59 && m->hz <= 61) {
            *flag = "--mode";
            snprintf(value, vcap, "%dx%d@%.3fHz", m->width, m->height, m->hz);
            snprintf(res, rcap, "%s", value);
            return 0;
        }
    }
    if (strcmp(h->name, "DP-1") == 0 && path_exists(P.validated_mode)) {
        char buf[256];
        bool truncated;
        if (read_text(P.validated_mode, buf, sizeof buf, &truncated) < 0)
            return -1;
        if (!truncated && strcmp(py_strip(buf), h->name) == 0) {
            *flag = "--custom-mode";
            snprintf(value, vcap, "1920x1080@60");
            snprintf(res, rcap, "1920x1080@60Hz");
            return 0;
        }
    }
    const struct mode *m = best_mode(h->modes, h->nmodes);
    if (!m)
        return fail(ERR_VALUE, "The projector supplied no display modes");
    *flag = "--mode";
    snprintf(value, vcap, "%dx%d@%.3fHz", m->width, m->height, m->hz);
    snprintf(res, rcap, "%s", value);
    return 0;
}

static char g_external_result[256];

static int use_external(void)
{
    if (load_outputs() < 0)
        return -1;
    const struct head *chosen = NULL;
    for (int i = 0; i < g_outputs.n && !chosen; i++)
        if (strcmp(g_outputs.heads[i].name, INTERNAL_OUTPUT) != 0)
            chosen = &g_outputs.heads[i];
    if (!chosen)
        return fail(ERR_RUNTIME, "No wired display is connected");
    const char *edid[] = {"sudo", "-n", P.hdmi_edid_helper, "apply", NULL};
    if (action(edid, 5, RUN_INHERIT) < 0)
        return -1;
    const char *flag;
    char value[64], resolution[64];
    if (mode_option(chosen, &flag, value, sizeof value, resolution, sizeof resolution) < 0)
        return -1;
    /* argv[1] is "--dryrun" for the test pass; &argv[1] is the real command */
    const char *argv[] = {"wlr-randr", "--dryrun", "--output", chosen->name, "--on", flag, value,
                          "--pos", "0,0", "--adaptive-sync", "disabled", "--output",
                          INTERNAL_OUTPUT, "--off", "--adaptive-sync", "disabled", NULL};
    if (run_checked(argv, 8, RUN_INHERIT, NULL) < 0)
        return -1;
    argv[1] = "wlr-randr";
    if (action(&argv[1], 8, RUN_INHERIT) < 0 || wait_for_wired_audio() < 0)
        return -1;
    ensure_eden_fullscreen();
    snprintf(g_external_result, sizeof g_external_result, "%s · %s", chosen->name, resolution);
    return 0;
}

static int restore(void)
{
    if (load_outputs() < 0)
        return -1;
    const char *argv[7 + 3 * MAX_HEADS + 1] = {"wlr-randr", "--output", INTERNAL_OUTPUT, "--on",
                                               "--preferred", "--adaptive-sync", "enabled"};
    int n = 7;
    for (int i = 0; i < g_outputs.n; i++) {
        const struct head *h = &g_outputs.heads[i];
        if (strcmp(h->name, INTERNAL_OUTPUT) != 0 && h->enabled) {
            argv[n++] = "--output";
            argv[n++] = h->name;
            argv[n++] = "--off";
        }
    }
    argv[n] = NULL;
    if (action(argv, 8, RUN_INHERIT) < 0 || restore_wired_audio() < 0)
        return -1;
    const char *edid[] = {"sudo", "-n", P.hdmi_edid_helper, "clear", NULL};
    if (action(edid, 5, RUN_INHERIT) < 0)
        return -1;
    ensure_eden_fullscreen();
    return 0;
}

/* ------------------------------------------------------------------ guard */

/* Wi-Fi Direct: the Python asked nmcli for a connected wifi-p2p device; the
 * guard reads sysfs instead - a P2P group interface (p2p-*) that is up. */
static int p2p_group_up(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/class/net", P.sysfs);
    int dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return fail_os(errno, path);
    int found = 0;
    while (!found) {
        ssize_t n = getdents64(dfd, g_dents, sizeof g_dents);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int err = errno;
            close(dfd);
            return fail_os(err, path);
        }
        if (n == 0)
            break;
        for (ssize_t off = 0; off < n && !found;) {
            struct dirent64 *d = (struct dirent64 *)(g_dents + off);
            off += d->d_reclen;
            if (strncmp(d->d_name, "p2p-", 4) != 0)
                continue;
            char rel[NAME_MAX + 16], v[32];
            snprintf(rel, sizeof rel, "%s/operstate", d->d_name);
            if (read_small_at(dfd, rel, v, sizeof v) > 0 && strcmp(py_strip(v), "up") == 0) {
                found = 1;
                break;
            }
            snprintf(rel, sizeof rel, "%s/carrier", d->d_name);
            if (read_small_at(dfd, rel, v, sizeof v) > 0 && strcmp(py_strip(v), "1") == 0)
                found = 1;
        }
    }
    close(dfd);
    return found;
}

/* A wired connector (any DRM connector but eDP) the kernel reports as
 * connected.  Unlike the compositor's head list this stays steady while the
 * EDID override re-probes DP-1, so it marks real plug-ins only. */
static int wired_connected(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/class/drm", P.sysfs);
    int dfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return fail_os(errno, path);
    int found = 0;
    while (!found) {
        ssize_t n = getdents64(dfd, g_dents, sizeof g_dents);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            int err = errno;
            close(dfd);
            return fail_os(err, path);
        }
        if (n == 0)
            break;
        for (ssize_t off = 0; off < n && !found;) {
            struct dirent64 *d = (struct dirent64 *)(g_dents + off);
            off += d->d_reclen;
            if (strncmp(d->d_name, "card", 4) != 0 || !strchr(d->d_name, '-') ||
                strstr(d->d_name, "-eDP-"))
                continue;
            char rel[NAME_MAX + 16], v[32];
            snprintf(rel, sizeof rel, "%s/status", d->d_name);
            if (read_small_at(dfd, rel, v, sizeof v) > 0 && strcmp(py_strip(v), "connected") == 0)
                found = 1;
        }
    }
    close(dfd);
    return found;
}

struct guard_state {
    bool have_internal;    /* eDP-1 listed */
    bool internal_enabled;
    int internal_sync;     /* eDP-1 adaptive sync: 1, 0, -1 = unknown */
    bool external_listed;  /* any other output listed (connected) */
    bool external_enabled; /* any other output enabled */
    bool plug_pending;     /* a wired display was plugged in and not switched to yet */
    bool p2p_up;           /* Wi-Fi Direct group up (read only when eDP-1 is on) */
    bool saved_hdmi;       /* claw-audio-before-hdmi exists */
    bool edid_marker;      /* claw-hdmi-edid-active exists */
    bool audio_mode;       /* claw-miracast-audio-active exists */
    bool saved_audio;      /* claw-audio-before-miracast exists */
    int miracast_sink;     /* gnome_network_displays_ sink: 1, 0, -1 = not queried */
};

enum {
    ACT_RESTORE = 1u << 0,
    ACT_SYNC_ON = 1u << 1,
    ACT_SYNC_OFF = 1u << 2,
    ACT_AUDIO_PROJECTOR = 1u << 3,
    ACT_AUDIO_DISABLE = 1u << 4,
    ACT_NEED_SINK = 1u << 5, /* the audio branch needs miracast_sink first */
    ACT_EXTERNAL = 1u << 6,
};

struct guard_plan {
    unsigned actions;
    bool casting, in_use;
};

/* The guard's decisions as a pure function of the observed state. */
static struct guard_plan guard_decide(const struct guard_state *s)
{
    struct guard_plan p = {0};
    bool internal_on = s->have_internal && s->internal_enabled;
    p.casting = internal_on && s->p2p_up;
    if (s->plug_pending && s->external_listed && (!s->external_enabled || internal_on) && !p.casting) {
        /* plug and play, also when labwc enabled a native-EDID display next to
         * the panel itself; `external` also sets the panel's sync */
        p.actions |= ACT_EXTERNAL;
    } else if (s->have_internal && !s->internal_enabled && !s->external_enabled) {
        p.actions |= ACT_RESTORE;
    } else if (internal_on) {
        if (!s->external_enabled && (s->saved_hdmi || s->edid_marker))
            p.actions |= ACT_RESTORE;
        int should_sync = !s->external_enabled && !p.casting;
        if (s->internal_sync != should_sync)
            p.actions |= should_sync ? ACT_SYNC_ON : ACT_SYNC_OFF;
    }
    if (p.casting && s->audio_mode) {
        p.actions |= ACT_AUDIO_PROJECTOR;
    } else if (!p.casting && (s->audio_mode || s->saved_audio)) {
        if (s->miracast_sink < 0)
            p.actions |= ACT_NEED_SINK;
        else if (!s->miracast_sink)
            p.actions |= ACT_AUDIO_DISABLE;
    }
    p.in_use = s->external_enabled || p.casting;
    return p;
}

static unsigned g_logged_prev, g_logged_now;

/* Log an action unless the previous check already logged it (the projector
 * audio step repeats every 2 s while casting). */
static void log_action(unsigned bit, const char *what)
{
    g_logged_now |= bit;
    if (!(g_logged_prev & bit))
        glog("%s", what);
}

#define PLUG_TRIES 3 /* switch attempts per plug-in (labwc may list the head late) */

/* Plug-in edge: set when a wired connector turns connected, cleared once the
 * display is on, on unplug or after PLUG_TRIES.  Choosing the handheld while
 * the cable stays in is therefore never undone. */
static bool g_wired_seen, g_plug_pending;
static int g_plug_tries;

static int guard_check(bool *in_use)
{
    struct guard_state s = {.internal_sync = -1, .miracast_sink = -1};
    g_logged_prev = g_logged_now;
    g_logged_now = 0;
    int wired = wired_connected();
    if (wired < 0)
        return -1;
    if (wired && !g_wired_seen) {
        g_plug_pending = true;
        g_plug_tries = 0;
    }
    g_wired_seen = wired;
    g_plug_pending = g_plug_pending && wired;
    if (load_outputs() < 0)
        return -1;
    for (int i = 0; i < g_outputs.n; i++) {
        const struct head *h = &g_outputs.heads[i];
        if (strcmp(h->name, INTERNAL_OUTPUT) != 0) {
            s.external_listed = true;
            s.external_enabled |= h->enabled;
        } else if (!s.have_internal) {
            s.have_internal = true;
            s.internal_enabled = h->enabled;
            s.internal_sync = h->adaptive_sync;
        }
    }
    if (s.have_internal && s.internal_enabled) {
        int up = p2p_group_up();
        if (up < 0)
            return -1;
        s.p2p_up = up;
    }
    if (s.external_enabled && !(s.have_internal && s.internal_enabled))
        g_plug_pending = false; /* already on the wired display alone */
    s.plug_pending = g_plug_pending;
    s.saved_hdmi = path_exists(P.saved_hdmi);
    s.edid_marker = path_exists(P.hdmi_edid_marker);
    struct guard_plan plan = guard_decide(&s);
    if (g_dry_run)
        printf("dry-run: state internal=%s sync=%d external=%d p2p=%d casting=%d hdmi_saved=%d "
               "edid_marker=%d plug=%d\n",
               !s.have_internal ? "absent" : s.internal_enabled ? "on" : "off", s.internal_sync,
               s.external_enabled, s.p2p_up, plan.casting, s.saved_hdmi, s.edid_marker,
               s.plug_pending);

    if (plan.actions & ACT_EXTERNAL) {
        log_action(ACT_EXTERNAL, "external: wired display plugged in");
        g_plug_pending = ++g_plug_tries < PLUG_TRIES;
        if (use_external() < 0)
            return -1;
        glog("external: %s", g_external_result);
        g_plug_pending = s.plug_pending = false;
        s.external_enabled = true;
    }
    if (plan.actions & ACT_RESTORE) {
        log_action(ACT_RESTORE, "restore");
        if (restore() < 0)
            return -1;
    }
    if (plan.actions & (ACT_SYNC_ON | ACT_SYNC_OFF)) {
        bool on = plan.actions & ACT_SYNC_ON;
        const char *argv[] = {"wlr-randr", "--output", INTERNAL_OUTPUT, "--adaptive-sync",
                              on ? "enabled" : "disabled", NULL};
        log_action(on ? ACT_SYNC_ON : ACT_SYNC_OFF, on ? "adaptive-sync enabled" : "adaptive-sync disabled");
        if (action(argv, 8, RUN_INHERIT) < 0)
            return -1;
    }

    s.audio_mode = path_exists(P.audio_mode);
    s.saved_audio = path_exists(P.saved_audio);
    plan = guard_decide(&s);
    if (plan.actions & ACT_NEED_SINK) {
        int present = miracast_sink_present();
        if (present < 0)
            return -1;
        s.miracast_sink = present;
        plan = guard_decide(&s);
    }
    if (plan.actions & (ACT_AUDIO_PROJECTOR | ACT_AUDIO_DISABLE)) {
        bool projector = plan.actions & ACT_AUDIO_PROJECTOR;
        const char *argv[] = {P.audio_helper, projector ? "projector" : "disable", NULL};
        log_action(projector ? ACT_AUDIO_PROJECTOR : ACT_AUDIO_DISABLE,
                   projector ? "audio projector" : "audio disable");
        if (action(argv, 8, RUN_INHERIT) < 0)
            return -1;
    }
    ensure_eden_fullscreen();
    *in_use = plan.in_use;
    return 0;
}

static int g_uevent_fd = -1, g_inotify_fd = -1;
static char g_uevent_buf[8192];
static char g_inotify_buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

/* A kernel uevent "ACTION@DEVPATH\0KEY=VALUE\0..." about a display or a
 * Wi-Fi Direct link?  Later duplicates of a key win, like the Python dict. */
static bool uevent_relevant(const char *msg, size_t len)
{
    const char *end = msg + len, *p = memchr(msg, '\0', len);
    const char *subsystem = NULL, *interface = "";
    size_t sub_len = 0, if_len = 0;
    if (!p)
        return false;
    for (p++; p < end;) {
        size_t n = strnlen(p, (size_t)(end - p));
        if (n >= 10 && memcmp(p, "SUBSYSTEM=", 10) == 0)
            subsystem = p + 10, sub_len = n - 10;
        else if (n >= 10 && memcmp(p, "INTERFACE=", 10) == 0)
            interface = p + 10, if_len = n - 10;
        p += n + 1;
    }
    if (!subsystem)
        return false;
    if (sub_len == 3 && memcmp(subsystem, "drm", 3) == 0)
        return true;
    return sub_len == 3 && memcmp(subsystem, "net", 3) == 0 && if_len >= 4 &&
           memcmp(interface, "p2p-", 4) == 0;
}

/* Any inotify event in the buffer about screencast.log? */
static bool inotify_relevant(const char *data, size_t len)
{
    const size_t header = sizeof(struct inotify_event);
    const size_t want = strlen(SCREENCAST_LOG_NAME);
    for (size_t off = 0; off + header <= len;) {
        struct inotify_event ev;
        memcpy(&ev, data + off, header);
        size_t avail = len - off - header, n = ev.len < avail ? ev.len : avail;
        const char *name = data + off + header;
        while (n && name[n - 1] == '\0')
            n--;
        if (n == want && memcmp(name, SCREENCAST_LOG_NAME, want) == 0)
            return true;
        off += header + ev.len;
    }
    return false;
}

/* Kernel uevents (display hotplug, Wi-Fi Direct links) and screencast log
 * writes.  Like the Python, both sources are needed for event mode. */
static bool open_sources(void)
{
    g_uevent_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (g_uevent_fd >= 0) {
        struct sockaddr_nl sa = {.nl_family = AF_NETLINK, .nl_pid = 0, .nl_groups = 1};
        if (bind(g_uevent_fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
            close(g_uevent_fd);
            g_uevent_fd = -1;
        }
    }
    g_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify_fd >= 0 &&
        inotify_add_watch(g_inotify_fd, P.screencast_dir,
                          IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE) < 0) {
        close(g_inotify_fd);
        g_inotify_fd = -1;
    }
    if (g_uevent_fd >= 0 && g_inotify_fd >= 0)
        return true;
    if (g_uevent_fd >= 0)
        close(g_uevent_fd);
    if (g_inotify_fd >= 0)
        close(g_inotify_fd);
    g_uevent_fd = g_inotify_fd = -1;
    return false;
}

static bool drain_uevents(void)
{
    bool changed = false;
    for (;;) {
        ssize_t n = recv(g_uevent_fd, g_uevent_buf, sizeof g_uevent_buf, MSG_DONTWAIT);
        if (n > 0)
            changed |= uevent_relevant(g_uevent_buf, (size_t)n);
        else if (n < 0 && errno == EINTR)
            continue;
        else if (n < 0 && errno == ENOBUFS)
            changed = true; /* events were lost: check again */
        else
            return changed;
    }
}

static bool drain_inotify(void)
{
    bool changed = false;
    for (;;) {
        ssize_t n = read(g_inotify_fd, g_inotify_buf, sizeof g_inotify_buf);
        if (n > 0)
            changed |= inotify_relevant(g_inotify_buf, (size_t)n);
        else if (n < 0 && errno == EINTR)
            continue;
        else
            return changed;
    }
}

/* True on a display/cast change, false when timeout_ms (-1 = forever) passes
 * or a stop was requested.  Without both sources: the old 2 s sleep. */
static bool wait_for_change(int timeout_ms)
{
    struct pollfd fds[3];
    int n = 0;
    bool events = g_uevent_fd >= 0 && g_inotify_fd >= 0;
    if (events) {
        fds[n++] = (struct pollfd){.fd = g_uevent_fd, .events = POLLIN};
        fds[n++] = (struct pollfd){.fd = g_inotify_fd, .events = POLLIN};
    } else {
        timeout_ms = BUSY_POLL_MS;
    }
    if (g_sigfd >= 0)
        fds[n++] = (struct pollfd){.fd = g_sigfd, .events = POLLIN};
    long long deadline = timeout_ms < 0 ? 0 : now_ms() + timeout_ms;
    for (;;) {
        int wait = -1;
        if (timeout_ms >= 0) {
            long long left = deadline - now_ms();
            if (left <= 0)
                return false;
            wait = (int)left;
        }
        int ready = n ? poll(fds, (nfds_t)n, wait) : (sleep_ms(wait), 0);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0)
            return false;
        if (g_sigfd >= 0 && fds[n - 1].revents && drain_signals())
            return false;
        bool changed = false;
        if (events && fds[0].revents)
            changed |= drain_uevents();
        if (events && fds[1].revents)
            changed |= drain_inotify();
        if (changed)
            return true;
    }
}

static char g_stdout_buf[4096];

static int guard(void)
{
    g_guard_mode = true;
    setvbuf(stdout, g_stdout_buf, _IOLBF, sizeof g_stdout_buf);
    sigset_t stop;
    sigemptyset(&stop);
    sigaddset(&stop, SIGTERM);
    sigaddset(&stop, SIGINT);
    if (sigprocmask(SIG_BLOCK, &stop, NULL) == 0) {
        g_sigfd = signalfd(-1, &stop, SFD_CLOEXEC | SFD_NONBLOCK);
        if (g_sigfd < 0)
            sigprocmask(SIG_UNBLOCK, &stop, NULL);
    }
    glog(open_sources() ? "guard: waiting for uevents and %s/" SCREENCAST_LOG_NAME
                        : "guard: no event sources (%s), checking every 2 s",
         P.screencast_dir);

    char last_error[sizeof g_err] = "";
    long long settle_until = 0;
    while (!g_stop) {
        bool in_use = true; /* on errors retry in 2 s, as before */
        if (guard_check(&in_use) < 0) {
            in_use = true;
            if (g_stop)
                break;
            if (strcmp(last_error, g_err) != 0) {
                glog("check failed: %s", g_err);
                snprintf(last_error, sizeof last_error, "%s", g_err);
            }
        } else if (last_error[0]) {
            glog("check ok again");
            last_error[0] = '\0';
        }
        /* A projector or cast needs the 2 s checks; otherwise sleep until the
         * kernel reports a display/Wi-Fi Direct change or the screencast log
         * is written. */
        bool idle = !in_use && now_ms() >= settle_until;
        if (wait_for_change(idle ? -1 : BUSY_POLL_MS))
            settle_until = now_ms() + SETTLE_MS;
    }
    glog("guard: stopped");
    return 0;
}

/* -------------------------------------------------------------------- CLI */

static void load_env(void)
{
    const char *dry = getenv("CLAW_DRY_RUN");
    const char *sysfs = getenv("CLAW_GUARD_SYSFS");
    const char *proc = getenv("CLAW_GUARD_PROC");
    g_dry_run = dry && *dry && strcmp(dry, "0") != 0;
    if (sysfs && *sysfs)
        P.sysfs = sysfs;
    if (proc && *proc)
        P.proc = proc;
}

static int claw_main(int argc, char **argv)
{
    load_env();
    if (runtime_init() < 0) {
        fprintf(stderr, "[Errno %d] %s\n", errno, strerror(errno));
        return 1;
    }
    const char *cmd = argc > 1 ? argv[1] : "";
    int rc;
    if (strcmp(cmd, "external") == 0) {
        rc = use_external();
        if (rc == 0)
            printf("%s\n", g_external_result);
    } else if (strcmp(cmd, "restore") == 0) {
        rc = restore();
    } else if (strcmp(cmd, "guard") == 0) {
        rc = guard();
    } else if (strcmp(cmd, "status") == 0) {
        rc = load_outputs();
        if (rc == 0)
            rc = outputs_json(&g_outputs);
        if (rc == 0) {
            fwrite(g_json, 1, g_json_len, stdout);
            putchar('\n');
        }
    } else if (strcmp(cmd, "eden") == 0) {
        ensure_eden_fullscreen();
        rc = 0;
    } else {
        fputs(USAGE "\n", stderr);
        return 1;
    }
    if (fflush(stdout) != 0 && rc == 0)
        rc = fail_os(errno, "<stdout>");
    if (rc < 0) {
        fprintf(stderr, "%s\n", g_err);
        return 1;
    }
    return 0;
}

#ifndef CLAW_TEST
int main(int argc, char **argv)
{
    return claw_main(argc, argv);
}
#endif
