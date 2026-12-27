/* claw-home-reset: return to the SDL launcher and close post-boot applications.
 *
 * Run as root by the Home key daemon. Raises the launcher, records the Home
 * press in /home/claw/.local/state/claw/home.seq (written as claw with
 * O_EXCL|O_NOFOLLOW, then renamed, so this root process cannot be redirected
 * onto system files), closes every toplevel except the launcher, lets Steam
 * flush Cloud saves, then SIGTERM/SIGKILLs every uid-1000 process that is not
 * part of the session baseline. Behaviour, order, timeouts and failure exits
 * match the former Python implementation, except that the baseline also keeps
 * the C session daemons: claw-bridge, claw-low-battery (comm claw-low-batter)
 * and claw-idle-power. claw-app-wait is not part of it: Home ends it like an app.
 *
 * Test switches (ignored for set-uid/AT_SECURE execution):
 *   CLAW_HOME_RESET_ROOT=DIR   prefix for every absolute path (fake /proc,
 *                              /run/user/1000, executables, home.seq); implies
 *                              dry-run signalling, all helper tools still run
 *                              (they are the fakes under DIR)
 *   CLAW_HOME_RESET_DRY_RUN=1  print "signal PID SIGTERM|SIGKILL" instead of
 *                              kill(2). Without a root this is scan-only: the
 *                              session is left alone (no logger, no wlrctl, no
 *                              Steam shutdown, no home.seq, no miracast restore);
 *                              only nmcli (read-only) and /proc are consulted, so
 *                              it is safe on the live system.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include "close-from.h"
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USER_ID 1000
#define PANELS "/opt/claw-sdl-launcher/integration/panels.py"

extern char **environ;

static const char *const BASELINE_NAMES[] = {
    "labwc", "swaybg", "pipewire", "wireplumber", "wayvnc", "mako",
    "Xwayland", "wvkbd-mobintl", "wvkbd-claw", "claw-launcher", "dbus-daemon",
    "xdg-desktop-por", "xdg-permission-", "xdg-document-po",
    "at-spi-bus-laun", "at-spi2-registr",
    "claw-bridge",             /* C controller bridge (labwc autostart loop) */
    "claw-low-batter",         /* C low-battery watcher; the kernel cuts comm to 15 characters */
    "claw-idle-power",         /* C idle-power daemon (comm is exactly 15 characters) */
    "claw-autostart", "claw-portals", "claw-touchpad",
    NULL};

static char proc_dir[PATH_MAX], runtime_dir[PATH_MAX], seq_path[PATH_MAX];
static char chpst[PATH_MAX], env_bin[PATH_MAX], wlrctl[PATH_MAX], nmcli[PATH_MAX], logger[PATH_MAX];
static char miracast[PATH_MAX], steam_sh[PATH_MAX];
static int dry_run, scan_only;

static char out_buf[1 << 20], windows[1 << 20], app_arg[(1 << 20) + 8];
static size_t out_len;
static char status_buf[16384], comm_buf[4096], cmd_buf[4 << 20], small_cmd[4096];
static struct target { long pid; unsigned long long start; } extra[65536];

static __attribute__((noreturn)) void fatal(const char *what, const char *detail)
{
    fflush(stdout);
    fprintf(stderr, "claw-home-reset: %s%s%s\n", what, detail ? ": " : "", detail ? detail : "");
    exit(1);
}

/* ---- Python text semantics (strict UTF-8, str.isspace, str.splitlines) ---- */

struct utf8 { unsigned need; unsigned char lo, hi; int bad; };

static void utf8_feed(struct utf8 *v, const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n && !v->bad; i++) {
        const unsigned char c = s[i];
        if (v->need) {
            if (c < v->lo || c > v->hi) v->bad = 1;
            v->lo = 0x80, v->hi = 0xBF, v->need--;
        } else if (c >= 0x80) {
            v->lo = 0x80, v->hi = 0xBF;
            if (c >= 0xC2 && c <= 0xDF) v->need = 1;
            else if (c >= 0xE0 && c <= 0xEF) { v->need = 2; if (c == 0xE0) v->lo = 0xA0; if (c == 0xED) v->hi = 0x9F; }
            else if (c >= 0xF0 && c <= 0xF4) { v->need = 3; if (c == 0xF0) v->lo = 0x90; if (c == 0xF4) v->hi = 0x8F; }
            else v->bad = 1;
        }
    }
}

static int utf8_ok(const struct utf8 *v) { return !v->bad && !v->need; }

static int utf8_valid(const char *s, size_t n)
{
    struct utf8 v = {0, 0x80, 0xBF, 0};
    utf8_feed(&v, (const unsigned char *)s, n);
    return utf8_ok(&v);
}

static size_t py_space(const unsigned char *s, size_t n, size_t i)
{
    const unsigned char c = s[i];
    if ((c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20)) return 1;
    if (c == 0xC2 && i + 1 < n && (s[i + 1] == 0x85 || s[i + 1] == 0xA0)) return 2;
    if (i + 2 >= n) return 0;
    if (c == 0xE1) return s[i + 1] == 0x9A && s[i + 2] == 0x80 ? 3 : 0;
    if (c == 0xE2 && s[i + 1] == 0x80)
        return s[i + 2] <= 0x8A || s[i + 2] == 0xA8 || s[i + 2] == 0xA9 || s[i + 2] == 0xAF ? 3 : 0;
    if (c == 0xE2) return s[i + 1] == 0x81 && s[i + 2] == 0x9F ? 3 : 0;
    return c == 0xE3 && s[i + 1] == 0x80 && s[i + 2] == 0x80 ? 3 : 0;
}

/* str.strip(): narrows [*start, *start + *len). */
static void py_strip(const char *text, size_t *start, size_t *len)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t a = *start, b = *start + *len, w;
    while (a < b && (w = py_space(s, b, a))) a += w;
    for (;;) {
        if (b > a && py_space(s, b, b - 1) == 1) b -= 1;
        else if (b >= a + 2 && py_space(s, b, b - 2) == 2) b -= 2;
        else if (b >= a + 3 && py_space(s, b, b - 3) == 3) b -= 3;
        else break;
    }
    *start = a;
    *len = b - a;
}

static size_t py_break(const unsigned char *s, size_t n, size_t i)
{
    const unsigned char c = s[i];
    if (c == '\r') return i + 1 < n && s[i + 1] == '\n' ? 2 : 1;
    if (c == '\n' || c == 0x0B || c == 0x0C || (c >= 0x1C && c <= 0x1E)) return 1;
    if (c == 0xC2 && i + 1 < n && s[i + 1] == 0x85) return 2;
    if (c == 0xE2 && i + 2 < n && s[i + 1] == 0x80 && (s[i + 2] == 0xA8 || s[i + 2] == 0xA9)) return 3;
    return 0;
}

/* str.splitlines() iteration. */
static int next_line(const char *text, size_t n, size_t *pos, size_t *start, size_t *len)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t i = *pos, b = 0;
    if (i >= n) return 0;
    while (i < n && !(b = py_break(s, n, i))) i++;
    *start = *pos;
    *len = i - *pos;
    *pos = i + b;
    return 1;
}

/* str.split() iteration. */
static int next_token(const char *text, size_t n, size_t *pos, size_t *start, size_t *len)
{
    const unsigned char *s = (const unsigned char *)text;
    size_t i = *pos, w;
    while (i < n && (w = py_space(s, n, i))) i += w;
    if (i >= n) return 0;
    *start = i;
    while (i < n && !py_space(s, n, i)) i++;
    *len = i - *start;
    *pos = i;
    return 1;
}

/* int(token) for decimal tokens: optional sign, single underscores between digits. */
static int py_int(const char *s, size_t n, long long *out)
{
    long long value = 0;
    size_t i = 0;
    int negative = 0, digits = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
    for (; i < n; i++) {
        if (s[i] == '_' && digits && i + 1 < n && s[i + 1] >= '0' && s[i + 1] <= '9') continue;
        if (s[i] < '0' || s[i] > '9' || value > (INT64_MAX - 9) / 10) return 0;
        value = value * 10 + (s[i] - '0');
        digits++;
    }
    if (!digits) return 0;
    *out = negative ? -value : value;
    return 1;
}

static int contains(const char *hay, size_t n, const char *needle)
{
    return memmem(hay, n, needle, strlen(needle)) != NULL;
}

static int equals(const char *s, size_t n, const char *literal)
{
    return strlen(literal) == n && !memcmp(s, literal, n);
}

/* ---- child processes ---- */

static double monotonic(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void pause_seconds(double seconds)
{
    struct timespec ts = {(time_t)seconds, (long)((seconds - (time_t)seconds) * 1e9)};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

enum { RUN_OK, RUN_SPAWN_FAILED, RUN_TIMEOUT };

/* subprocess.run(argv, timeout=..., capture_output=capture, text=True):
 * stdout+stderr are drained until EOF and the child must exit before the
 * deadline; on timeout the child gets SIGKILL and is reaped. Captured stdout
 * lands in out_buf (newlines translated as text mode does); *valid reports
 * whether stdout and stderr were strict UTF-8. */
static int run(char *const argv[], char *const envp[], int timeout_ms, int capture, int *status, int *valid)
{
    int out_pipe[2] = {-1, -1}, err_pipe[2] = {-1, -1}, rc;
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t defaults;
    struct utf8 out_v = {0, 0x80, 0xBF, 0}, err_v = {0, 0x80, 0xBF, 0};
    pid_t pid;

    out_len = 0;
    if (capture && (pipe2(out_pipe, O_CLOEXEC) < 0 || pipe2(err_pipe, O_CLOEXEC) < 0)) return RUN_SPAWN_FAILED;
    posix_spawn_file_actions_init(&actions);
    if (capture) {
        posix_spawn_file_actions_adddup2(&actions, out_pipe[1], 1);
        posix_spawn_file_actions_adddup2(&actions, err_pipe[1], 2);
    }
    /* Python ignores SIGPIPE/SIGXFSZ itself but restores them for children. */
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    sigaddset(&defaults, SIGXFSZ);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
    rc = posix_spawn(&pid, argv[0], &actions, &attr, argv, envp ? envp : environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (capture) {
        close(out_pipe[1]);
        close(err_pipe[1]);
    }
    if (rc) {
        if (capture) { close(out_pipe[0]); close(err_pipe[0]); }
        errno = rc;
        return RUN_SPAWN_FAILED;
    }

    const int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    const double deadline = monotonic() + timeout_ms / 1000.0;
    int open_out = capture, open_err = capture, exited = 0, timed_out = 0;
    while (open_out || open_err || !exited) {
        struct pollfd fds[3];
        int n = 0, out_i = -1, err_i = -1, pid_i = -1;
        const double left = deadline - monotonic();
        if (left <= 0) { timed_out = 1; break; }
        if (open_out) { out_i = n; fds[n++] = (struct pollfd){out_pipe[0], POLLIN, 0}; }
        if (open_err) { err_i = n; fds[n++] = (struct pollfd){err_pipe[0], POLLIN, 0}; }
        if (!exited && pidfd >= 0) { pid_i = n; fds[n++] = (struct pollfd){pidfd, POLLIN, 0}; }
        int wait_ms = (int)(left * 1000) + 1;
        if (!exited && pidfd < 0 && wait_ms > 5) wait_ms = 5;
        if (poll(fds, (nfds_t)n, wait_ms) < 0 && errno != EINTR) { timed_out = 1; break; }
        if (out_i >= 0 && fds[out_i].revents) {
            char chunk[65536];
            ssize_t got = read(out_pipe[0], chunk, sizeof chunk);
            if (got > 0) {
                utf8_feed(&out_v, (unsigned char *)chunk, (size_t)got);
                size_t keep = (size_t)got < sizeof out_buf - out_len ? (size_t)got : sizeof out_buf - out_len;
                memcpy(out_buf + out_len, chunk, keep);
                out_len += keep;
            } else if (got == 0 || errno != EINTR) {
                open_out = 0;
            }
        }
        if (err_i >= 0 && fds[err_i].revents) {
            char chunk[65536];
            ssize_t got = read(err_pipe[0], chunk, sizeof chunk);
            if (got > 0) utf8_feed(&err_v, (unsigned char *)chunk, (size_t)got);
            else if (got == 0 || errno != EINTR) open_err = 0;
        }
        if (!exited && (pid_i < 0 || fds[pid_i].revents)) {
            pid_t done = waitpid(pid, status, WNOHANG);
            exited = done == pid || (done < 0 && errno == ECHILD);
        }
    }
    if (timed_out && !exited) {
        kill(pid, SIGKILL);
        while (waitpid(pid, status, 0) < 0 && errno == EINTR) {}
    }
    if (pidfd >= 0) close(pidfd);
    if (capture) { close(out_pipe[0]); close(err_pipe[0]); }
    if (timed_out) return RUN_TIMEOUT;
    if (valid) *valid = utf8_ok(&out_v) && utf8_ok(&err_v);
    /* Text mode: "\r\n" and "\r" become "\n". */
    size_t w = 0;
    for (size_t r = 0; r < out_len; r++) {
        if (out_buf[r] == '\r') {
            out_buf[w++] = '\n';
            if (r + 1 < out_len && out_buf[r + 1] == '\n') r++;
        } else {
            out_buf[w++] = out_buf[r];
        }
    }
    out_len = w;
    return RUN_OK;
}

/* chpst -u claw env HOME=... XDG_RUNTIME_DIR=... WAYLAND_DISPLAY=<newest socket> ARGS */
static int user_command(const char *const args[], int timeout_ms, int timeout_allowed)
{
    char display[NAME_MAX + 32] = "WAYLAND_DISPLAY=wayland-0";
    char *argv[16];
    int n = 0, status = -1, valid = 1;
    DIR *dir = opendir(runtime_dir);
    if (dir) {
        struct dirent *entry;
        double best = 0;
        int found = 0;
        char path[PATH_MAX];
        struct stat st;
        while ((entry = readdir(dir))) {
            if (strncmp(entry->d_name, "wayland-", 8)) continue;
            if ((size_t)snprintf(path, sizeof path, "%s/%s", runtime_dir, entry->d_name) >= sizeof path ||
                stat(path, &st) < 0 || !S_ISSOCK(st.st_mode))
                continue;
            const double mtime = (double)st.st_mtim.tv_sec + (double)st.st_mtim.tv_nsec * 1e-9;
            if (!found || mtime > best) {            /* newest first; ties keep directory order */
                snprintf(display, sizeof display, "WAYLAND_DISPLAY=%s", entry->d_name);
                best = mtime;
                found = 1;
            }
        }
        closedir(dir);
    }
    argv[n++] = chpst; argv[n++] = (char *)"-u"; argv[n++] = (char *)"claw"; argv[n++] = env_bin;
    argv[n++] = (char *)"HOME=/home/claw"; argv[n++] = (char *)"XDG_RUNTIME_DIR=/run/user/1000";
    argv[n++] = display;
    for (; *args && n < 15; args++) argv[n++] = (char *)*args;
    argv[n] = NULL;
    switch (run(argv, NULL, timeout_ms, 1, &status, &valid)) {
    case RUN_SPAWN_FAILED: fatal(chpst, strerror(errno));
    case RUN_TIMEOUT:
        if (timeout_allowed) { out_len = 0; return -1; }
        fatal("command timed out", argv[7]);
    default:
        if (!valid) fatal("command output is not valid UTF-8", argv[7]);
        return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
    }
}

static void focus_launcher(void)
{
    /* The launcher unmaps itself while an app runs; its Home watcher raises it.
     * The list call is kept: it is how the Python chose (and timed) the selector. */
    if (user_command((const char *const[]){wlrctl, "toplevel", "list", NULL}, 3000, 0) < 0)
        fatal("window listing failed", wlrctl);
    user_command((const char *const[]){wlrctl, "toplevel", "focus", "app_id:claw-launcher", NULL}, 3000, 0);
}

/* ---- /proc ---- */

static ssize_t read_proc(long pid, const char *file, char *buf, size_t cap)
{
    char path[PATH_MAX];
    size_t len = 0;
    int fd;
    if ((size_t)snprintf(path, sizeof path, "%s/%ld/%s", proc_dir, pid, file) >= sizeof path) return -1;
    do fd = open(path, O_RDONLY | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    while (len < cap) {
        ssize_t got = read(fd, buf + len, cap - len);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { close(fd); return -1; }
        if (got == 0) break;
        len += (size_t)got;
    }
    close(fd);
    return (ssize_t)len;
}

/* First "Key:" line of a status file, int(line.split()[1]). */
static int status_field(const char *status, size_t n, const char *key, long long *value)
{
    size_t pos = 0, start, len;
    const size_t key_len = strlen(key);
    while (next_line(status, n, &pos, &start, &len)) {
        if (len < key_len || memcmp(status + start, key, key_len)) continue;
        size_t tpos = start, ts, tl;
        return next_token(status, start + len, &tpos, &ts, &tl) &&
               next_token(status, start + len, &tpos, &ts, &tl) && py_int(status + ts, tl, value);
    }
    return 0;
}

struct process { long pid; long long uid; const char *comm; size_t comm_len; size_t args_len, argv0_len; };

/* The status Name: line can contain the same truncated bytes as comm. */
static int read_process(long pid, struct process *p, int need_args)
{
    ssize_t n = read_proc(pid, "status", status_buf, sizeof status_buf);
    if (n < 0 || !status_field(status_buf, (size_t)n, "Uid:", &p->uid))
        return 0;
    ssize_t c = read_proc(pid, "comm", comm_buf, sizeof comm_buf);
    if (c < 0) return 0;
    size_t start = 0, len = (size_t)c;
    py_strip(comm_buf, &start, &len);
    p->comm = comm_buf + start;
    p->comm_len = len;
    ssize_t a = read_proc(pid, "cmdline", need_args ? cmd_buf : small_cmd, need_args ? sizeof cmd_buf : sizeof small_cmd);
    if (a < 0) return 0;
    p->pid = pid;
    p->args_len = (size_t)a;
    p->argv0_len = need_args ? strnlen(cmd_buf, (size_t)a) : 0;
    if (need_args)
        for (ssize_t i = 0; i < a; i++)
            if (!cmd_buf[i]) cmd_buf[i] = ' ';
    return 1;
}

static DIR *open_proc(void)
{
    DIR *dir = opendir(proc_dir);
    if (!dir) fatal(proc_dir, strerror(errno));
    return dir;
}

static long next_pid(DIR *dir)
{
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        const char *p = entry->d_name;
        long pid = 0;
        while (*p >= '0' && *p <= '9' && pid < 100000000) pid = pid * 10 + (*p++ - '0');
        if (!*p && p != entry->d_name) return pid;
    }
    return -1;
}

/* Preserve only this user's exact SDL Connect request and its live descendants. */
static int sdl_cast_request(long pid)
{
    static const char *const expected[] = {PANELS, "--kind", "Cast", "--operation", "Connect"};
    long seen[4096];
    size_t n_seen = 0;
    char status[16384];
    while (pid > 1) {
        long long uid, ppid;
        for (size_t i = 0; i < n_seen; i++)
            if (seen[i] == pid) return 0;
        if (n_seen == sizeof seen / sizeof *seen) return 0;
        seen[n_seen++] = pid;
        ssize_t n = read_proc(pid, "status", status, sizeof status);
        if (n < 0 || !utf8_valid(status, (size_t)n) || !status_field(status, (size_t)n, "Uid:", &uid)) return 0;
        if (uid != USER_ID) return 0;
        ssize_t a = read_proc(pid, "cmdline", small_cmd, sizeof small_cmd);
        if (a < 0) return 0;
        if ((size_t)a < sizeof small_cmd) {          /* longer command lines cannot match */
            const char *parts[7];
            size_t lens[7], count = 0;
            for (size_t i = 0; i < (size_t)a && count < 7;) {   /* split(b"\0"), empty parts dropped */
                size_t j = i;
                while (j < (size_t)a && small_cmd[j]) j++;
                if (j > i) parts[count] = small_cmd + i, lens[count++] = j - i;
                i = j + 1;
            }
            if ((count == 5 && equals(parts[0], lens[0], "/opt/claw-sdl-launcher/services/build/claw-panels")) ||
                (count == 6 && (equals(parts[0], lens[0], "python3") || equals(parts[0], lens[0], "/usr/bin/python3")) &&
                 equals(parts[1], lens[1], PANELS))) {
                int same = 1;
                for (size_t k = 1; k < 5; k++) same &= equals(parts[count - 5 + k], lens[count - 5 + k], expected[k]);
                if (same) return 1;
            }
        }
        if (!status_field(status, (size_t)n, "PPid:", &ppid)) return 0;
        pid = (long)ppid;
    }
    return 0;
}

static int is_baseline(const struct process *p, int casting)
{
    const char *comm = p->comm, *args = cmd_buf;
    const size_t cl = p->comm_len, al = p->args_len;
    const int python = equals(comm, cl, "python3");
    /* Preserve an already-started SDL cast request. */
    if (python && contains(args, al, PANELS) && contains(args, al, "--kind Cast --operation Connect")) return 1;
    for (const char *const *name = BASELINE_NAMES; *name; name++)
        if (equals(comm, cl, *name)) return 1;
    if (casting && equals(comm, cl, "gnome-network-d")) {
        size_t start = 0, len = al;
        py_strip(args, &start, &len);
        if (equals(args + start, len, "gnome-network-displays")) return 1;
    }
    if (casting && equals(comm, cl, "gst-launch-1.0") && contains(args, al, "audiotestsrc wave=silence is-live=true") &&
        contains(args, al, "pulsesink device=gnome_network_displays_"))
        return 1;
    if (equals(comm, cl, "dbus-run-sessio") && contains(args, al, "labwc")) return 1;
    if (equals(comm, cl, "sh") && contains(args, al, "/home/claw/.config/labwc/autostart")) return 1;
    if (python && contains(args, al, "/usr/local/bin/claw-touchpad")) return 1;
    if (equals(comm, cl, "ld-linux-x86-64") &&
        contains(args, al, "/opt/claw-app-runtime/usr/libexec/xdg-desktop-portal")) return 1;
    if (equals(comm, cl, "bwrap") &&
        (contains(args, al, "/usr/local/bin/claw-touchpad") ||
         contains(args, al, "/opt/claw-miracast/bin/xdg-desktop-portal-wlr") ||
         contains(args, al, "/usr/libexec/xdg-desktop-portal") ||
         contains(args, al, "/usr/libexec/xdg-permission-store") ||
         contains(args, al, "/usr/bin/mako"))) return 1;
    if (python && (contains(args, al, "/opt/claw-sdl-launcher/integration/bridge.py") ||
                   contains(args, al, "/opt/claw-sdl-launcher/integration/launch.py")))
        return 1;
    if (python && contains(args, al, "/home/claw/.local/bin/claw_low_battery.py")) return 1;
    /* C successors: claw-launch supervises a game and ends it on Home itself, a started
       cast request survives like its Python form, and the supervised display guard would
       only be restarted by s6. */
    if (equals(comm, cl, "claw-launch")) return 1;
    if (equals(comm, cl, "claw-panels") && contains(args, al, "--kind Cast --operation Connect")) return 1;
    if (equals(comm, cl, "claw-display-ou") && contains(args, al, "guard")) return 1;
    if (equals(comm, cl, "ip") && contains(args, al, "monitor address")) return 1;  /* VNC cable watcher */
    return 0;
}

static int projector_connected(void)
{
    static char *envp[8192];
    size_t n = 0;
    int status = 0, valid = 1, replaced = 0;
    char *argv[] = {nmcli, (char *)"-t", (char *)"-f", (char *)"DEVICE,TYPE,STATE", (char *)"device", (char *)"status", NULL};
    for (char **e = environ; *e && n < sizeof envp / sizeof *envp - 2; e++) {
        if (!strncmp(*e, "LC_ALL=", 7)) {
            if (replaced) continue;
            envp[n++] = (char *)"LC_ALL=C";
            replaced = 1;
        } else {
            envp[n++] = *e;
        }
    }
    if (!replaced) envp[n++] = (char *)"LC_ALL=C";
    envp[n] = NULL;
    if (run(argv, envp, 4000, 1, &status, &valid) != RUN_OK) return 0;
    if (!valid) fatal("nmcli output is not valid UTF-8", NULL);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) return 0;
    size_t pos = 0, start, len;
    while (next_line(out_buf, out_len, &pos, &start, &len)) {
        const char *line = out_buf + start, *a = memchr(line, ':', len);
        if (!a) continue;
        const char *b = memchr(a + 1, ':', len - (size_t)(a + 1 - line));
        if (!b || memchr(b + 1, ':', len - (size_t)(b + 1 - line))) continue;
        if (equals(a + 1, (size_t)(b - a - 1), "wifi-p2p") && equals(b + 1, len - (size_t)(b + 1 - line), "connected"))
            return 1;
    }
    return 0;
}

static void show_home(void)
{
    gid_t groups[NGROUPS_MAX];
    char seq_tmp[sizeof seq_path + sizeof ".XXXXXX"];
    snprintf(seq_tmp, sizeof seq_tmp, "%s.XXXXXX", seq_path);
    const char *failed = seq_tmp;
    int err = 0, fd;
    focus_launcher();
    /* The state directory belongs to claw: write as claw and never follow
     * a link planted there, so this root process cannot be redirected onto
     * system files. */
    const int n_groups = getgroups(NGROUPS_MAX, groups);
    if (n_groups < 0) fatal("getgroups", strerror(errno));
    if (setgroups(0, NULL) < 0) fatal("setgroups", strerror(errno));
    if (setegid(USER_ID) < 0) fatal("setegid", strerror(errno));
    if (seteuid(USER_ID) < 0) fatal("seteuid", strerror(errno));
    fd = mkstemp(seq_tmp);
    if (fd < 0) {
        err = errno;
    } else {
        struct timespec now;
        char text[32];
        clock_gettime(CLOCK_REALTIME, &now);
        const int len = snprintf(text, sizeof text, "%lld", (long long)now.tv_sec * 1000000000LL + now.tv_nsec);
        ssize_t put;
        do put = write(fd, text, (size_t)len); while (put < 0 && errno == EINTR);
        if (put != len) err = put < 0 ? errno : EIO;
        if (close(fd) < 0 && errno != EINTR && !err) err = errno;
        if (!err && rename(seq_tmp, seq_path) < 0) err = errno, failed = seq_path;
        if (err) unlink(seq_tmp);
    }
    if (seteuid(0) < 0 || setegid(0) < 0 || setgroups((size_t)n_groups, groups) < 0)
        fatal("restoring root privileges", strerror(errno));
    if (err) fatal(failed, strerror(err));
}

/* A process can outlive its leader, making /proc/PID/exe vanish while other
 * tasks still hold the executable mappings. */
static int mapped_executable(long pid)
{
    char path[PATH_MAX], maps[1 << 20];
    ssize_t n = read_proc(pid, "maps", maps, sizeof maps);
    if (n > 0 && contains(maps, (size_t)n, "/")) return 1;
    char tasks_path[PATH_MAX];
    if ((size_t)snprintf(tasks_path, sizeof tasks_path, "%s/%ld/task", proc_dir, pid) >= sizeof tasks_path)
        return 0;
    DIR *tasks = opendir(tasks_path);
    if (!tasks) return 0;
    struct dirent *entry;
    while ((entry = readdir(tasks))) {
        if (!entry->d_name[0] || strspn(entry->d_name, "0123456789") != strlen(entry->d_name)) continue;
        if ((size_t)snprintf(path, sizeof path, "task/%s/maps", entry->d_name) >= sizeof path) continue;
        n = read_proc(pid, path, maps, sizeof maps);
        if (n > 0 && contains(maps, (size_t)n, "/")) { closedir(tasks); return 1; }
    }
    closedir(tasks);
    return 0;
}

static int reset_target(long pid, int casting)
{
    struct process p;
    char exe[64];
    struct stat before, after;
    pid_t sid = -1;
    int have_exe = 0;
    if (!dry_run) {
        snprintf(exe, sizeof exe, "/proc/%ld/exe", pid);
        sid = getsid((pid_t)pid);
        if (sid < 0) return 0;
        if (stat(exe, &before) == 0) have_exe = 1;
        else if (errno != ENOENT || !mapped_executable(pid)) return 0;
    }
    if (!read_process(pid, &p, 1) || p.uid != USER_ID || is_baseline(&p, casting) || sdl_cast_request(pid))
        return 0;
    if (dry_run) return 1;
    if (getsid((pid_t)pid) != sid) return 0;
    if (have_exe) return stat(exe, &after) == 0 && before.st_dev == after.st_dev && before.st_ino == after.st_ino;
    return mapped_executable(pid) && read_process(pid, &p, 1) && p.uid == USER_ID &&
           !is_baseline(&p, casting) && !sdl_cast_request(pid);
}

static int proc_start(long pid, unsigned long long *start)
{
    char buf[4096], *end;
    ssize_t n = read_proc(pid, "stat", buf, sizeof buf - 1);
    if (n <= 0) return 0;
    buf[n] = 0;
    char *p = strrchr(buf, ')'); /* comm can contain spaces and parentheses */
    for (int field = 3; p && field <= 22; field++) p = strchr(p + 1, ' ');
    if (!p) return 0;
    errno = 0;
    *start = strtoull(p + 1, &end, 10);
    return !errno && end != p + 1 && *end == ' ';
}

static int signal_target(struct target *target, int sig, int casting)
{
    long pid = target->pid;
    if (dry_run) {
        if (sig == SIGTERM && !reset_target(pid, casting)) return 0;
        printf("signal %ld %s\n", pid, sig == SIGTERM ? "SIGTERM" : "SIGKILL");
        return 1;
    }
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) {
        if (errno == ESRCH) return 0;
        fatal("pidfd_open", strerror(errno));
    }
    unsigned long long start;
    int sent = 0;
    if (proc_start(pid, &start) && (sig == SIGTERM || start == target->start) && reset_target(pid, casting)) {
        sent = syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0) == 0;
        if (!sent && errno != ESRCH) fatal("pidfd_send_signal", strerror(errno));
        if (sent) target->start = start;
    }
    close(fd);
    return sent;
}

/* Python coerces the C locale to C.UTF-8 and exports LC_CTYPE to its children. */
static void coerce_c_locale(void)
{
    const char *all = getenv("LC_ALL"), *coerce = getenv("PYTHONCOERCECLOCALE");
    if ((all && *all) || (coerce && !strcmp(coerce, "0"))) return;
    const char *current = setlocale(LC_CTYPE, "");
    if (!current || !strcmp(current, "C"))
        for (const char *const *target = (const char *const[]){"C.UTF-8", "C.utf8", "UTF-8", NULL}; *target; target++)
            if (setlocale(LC_CTYPE, *target)) {
                setenv("LC_CTYPE", *target, 1);
                break;
            }
    setlocale(LC_CTYPE, "C");
}

static void set_path(char *out, const char *root, const char *path)
{
    if ((size_t)snprintf(out, PATH_MAX, "%s%s", root, path) >= PATH_MAX) fatal("path too long", path);
}

int main(void)
{
    struct sigaction child = {.sa_handler = SIG_DFL};
    if (sigaction(SIGCHLD, &child, NULL) < 0) fatal("sigaction", strerror(errno));
    const char *root = "";
    struct process p;
    int status = 0;

    for (int fd = 0; fd < 3; fd++)
        if (fcntl(fd, F_GETFD) < 0) open("/dev/null", O_RDWR);
    close_from(3);
    coerce_c_locale();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGXFSZ, SIG_IGN);
    if (!getauxval(AT_SECURE)) {
        const char *test_root = getenv("CLAW_HOME_RESET_ROOT"), *dry = getenv("CLAW_HOME_RESET_DRY_RUN");
        if (test_root && *test_root) root = test_root, dry_run = 1;
        if (dry && !strcmp(dry, "1")) dry_run = 1, scan_only = !*root;
    }
    set_path(proc_dir, root, "/proc");
    set_path(runtime_dir, root, "/run/user/1000");
    set_path(seq_path, root, "/home/claw/.local/state/claw/home.seq");
    set_path(chpst, root, "/usr/bin/chpst");
    set_path(env_bin, root, "/usr/bin/env");
    set_path(wlrctl, root, "/usr/bin/wlrctl");
    set_path(nmcli, root, "/usr/bin/nmcli");
    set_path(logger, root, "/usr/bin/logger");
    set_path(miracast, root, "/usr/local/bin/claw-miracast-panel");
    set_path(steam_sh, root, "/home/claw/.local/share/Steam/steam.sh");

    char *log_argv[] = {logger, (char *)"-t", (char *)"claw-home",
                        (char *)"Closing apps while preserving the launcher and boot services", NULL};
    if (!scan_only && run(log_argv, NULL, 5000, 0, &status, NULL) == RUN_SPAWN_FAILED) fatal(logger, strerror(errno));

    int casting = projector_connected();
    if (!casting) {
        DIR *dir = open_proc();
        for (long pid; !casting && (pid = next_pid(dir)) >= 0;)
            casting = read_process(pid, &p, 0) && p.uid == USER_ID && sdl_cast_request(pid);
        closedir(dir);
    }
    if (!scan_only) show_home();

    size_t windows_len = 0, pos = 0, start, len;
    if (!scan_only) {
        if (user_command((const char *const[]){wlrctl, "toplevel", "list", NULL}, 3000, 0) < 0)
            fatal("window listing failed", wlrctl);
        windows_len = out_len;
        memcpy(windows, out_buf, out_len);
    }
    while (next_line(windows, windows_len, &pos, &start, &len)) {
        const char *colon = memchr(windows + start, ':', len);
        if (colon) len = (size_t)(colon - (windows + start));
        py_strip(windows, &start, &len);
        if (!len || equals(windows + start, len, "claw-launcher") ||
            (casting && equals(windows + start, len, "org.gnome.NetworkDisplays")))
            continue;
        memcpy(app_arg, "app_id:", 7);
        memcpy(app_arg + 7, windows + start, len);
        app_arg[7 + len] = '\0';
        user_command((const char *const[]){wlrctl, "toplevel", "close", app_arg, NULL}, 3000, 0);
    }

    /* Let Steam flush Cloud saves before ending its background processes. */
    int steam = 0;
    DIR *dir = open_proc();
    for (long pid; !scan_only && !steam && (pid = next_pid(dir)) >= 0;)
        steam = read_process(pid, &p, 0) && p.uid == USER_ID && equals(p.comm, p.comm_len, "steam");
    closedir(dir);
    if (steam) {
        user_command((const char *const[]){steam_sh, "-shutdown", NULL}, 5000, 1);
        pause_seconds(2);
    }

    size_t n_extra = 0;
    dir = open_proc();
    for (long pid; (pid = next_pid(dir)) >= 0;) {
        struct target target = {.pid = pid};
        if (!signal_target(&target, SIGTERM, casting)) continue;
        if (n_extra == sizeof extra / sizeof *extra) fatal("too many processes", NULL);
        extra[n_extra++] = target;
    }
    closedir(dir);
    pause_seconds(0.5);
    for (size_t i = 0; i < n_extra; i++)
        signal_target(&extra[i], SIGKILL, casting);
    if (!casting && !scan_only) {
        char *argv[] = {miracast, (char *)"restore", NULL};
        switch (run(argv, NULL, 3000, 0, &status, NULL)) {
        case RUN_SPAWN_FAILED: fatal(miracast, strerror(errno));
        case RUN_TIMEOUT: fatal("command timed out", miracast);
        default: break;
        }
    }
    if (!scan_only) focus_launcher();
    return 0;
}
