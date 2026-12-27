/*
 * claw-audio-output - route all playback to the Miracast monitor and restore
 * it on disconnect.  C17 port of the former Python helper; same CLI, files,
 * messages and exit codes:
 *
 *   claw-audio-output projector   default sink + streams -> gnome_network_displays_*
 *   claw-audio-output restore     back to the saved (or speaker) sink
 *   claw-audio-output enable      wait for the cast sink, 100 % volume, projector,
 *                                 start the silence feeder, mark audio mode
 *   claw-audio-output disable     clear audio mode, stop the feeder, restore
 *
 * Subprocesses are started with posix_spawn (argv arrays, no shell); pactl
 * calls time out after 4 s like the Python.  CLAW_DRY_RUN=1 prints every
 * state-changing pactl call, file write, feeder start and kill instead of
 * performing it (read-only pactl queries still run).
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-audio-output claw-audio-output.c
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
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define USAGE "usage: claw-audio-output projector|restore|enable|disable"
#define MIRACAST_PREFIX "gnome_network_displays_"
#define SPEAKER_MARK "__Speaker__sink"
#define PACTL_TIMEOUT 4
#ifndef ENABLE_TIMEOUT_MS /* tests shorten the wait for the cast sink */
#define ENABLE_TIMEOUT_MS 20000
#endif
#define ENABLE_POLL_MS 250

struct audio_paths {
    const char *saved;      /* sink in use before the cast */
    const char *mode;       /* "cast audio active" marker */
    const char *feeder_pid; /* pid of the gst-launch silence feeder */
    const char *proc;       /* procfs root (tests use a fake one) */
};

static struct audio_paths P = {
    .saved = "/run/user/1000/claw-audio-before-miracast",
    .mode = "/run/user/1000/claw-miracast-audio-active",
    .feeder_pid = "/run/user/1000/claw-miracast-silence.pid",
    .proc = "/proc",
};

/* ------------------------------------------------------------------ errors */

static char g_err[1024];
static bool g_dry_run;

static int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
    return -1;
}

static int fail_os(int err, const char *what)
{
    return fail("[Errno %d] %s: '%s'", err, strerror(err), what);
}

/* Python's repr of the argv list, for CalledProcessError-style messages. */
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

/* ------------------------------------------------------- process runtime */

#define RUN_FAILED INT_MIN /* spawn error or timeout, g_err set */

enum run_mode { RUN_INHERIT, RUN_CAPTURE, RUN_QUIET };

struct capture {
    char *buf;
    size_t cap; /* includes room for the terminating NUL */
    size_t len;
    bool truncated;
};

static int g_devnull = -1, g_capture_fd = -1;
static posix_spawnattr_t g_attr, g_attr_detached;
static posix_spawn_file_actions_t g_fa_inherit, g_fa_capture, g_fa_quiet, g_fa_detached;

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

/* One-time setup: everything a spawn needs is prepared here, so running a
 * command later allocates nothing.  The capture pipe's write end is always
 * dup'ed onto the reserved descriptor g_capture_fd. */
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
    posix_spawnattr_init(&g_attr_detached);
    posix_spawnattr_setsigmask(&g_attr_detached, &none);
    posix_spawnattr_setsigdefault(&g_attr_detached, &dflt);
    posix_spawnattr_setflags(&g_attr_detached, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF |
                                                   POSIX_SPAWN_SETSID);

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
    posix_spawn_file_actions_init(&g_fa_detached);
    posix_spawn_file_actions_adddup2(&g_fa_detached, g_devnull, STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&g_fa_detached, g_devnull, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&g_fa_detached, g_devnull, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&g_fa_detached, 3);
    ready = true;
    return 0;
}

/* Run argv (PATH lookup) and wait up to timeout_s.  Returns the exit status,
 * -signal when killed by a signal, or RUN_FAILED (spawn error / timeout).
 * On timeout the child's process group is killed, like Popen.kill(). */
static int run(const char *const *argv, int timeout_s, enum run_mode mode, struct capture *cap)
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
            return fail("[Errno %d] %s", errno, strerror(errno)), RUN_FAILED;
        if (dup3(p[1], g_capture_fd, O_CLOEXEC) < 0) {
            int err = errno;
            close(p[0]);
            close(p[1]);
            return fail("[Errno %d] %s", err, strerror(err)), RUN_FAILED;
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
                           &g_attr, (char *const *)argv, environ);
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
        fail("[Errno %d] %s", err, strerror(err));
        return RUN_FAILED;
    }

    long long deadline = now_ms() + timeout_s * 1000LL;
    bool exited = false;
    int status = 0;
    while (!exited || rd >= 0) {
        struct pollfd fds[2];
        int n = 0, ipid = -1, ipipe = -1;
        if (!exited) {
            fds[n] = (struct pollfd){.fd = pidfd, .events = POLLIN};
            ipid = n++;
        }
        if (rd >= 0) {
            fds[n] = (struct pollfd){.fd = rd, .events = POLLIN};
            ipipe = n++;
        }
        long long left = deadline - now_ms();
        int ready = left > 0 ? poll(fds, (nfds_t)n, (int)(left > INT_MAX ? INT_MAX : left)) : 0;
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0) {
            if (!exited) {
                kill(-pid, SIGKILL);
                waitpid(pid, NULL, 0);
            } else {
                kill(-pid, SIGKILL); /* a grandchild still holds the pipe */
            }
            if (rd >= 0)
                close(rd);
            close(pidfd);
            char cmd[512];
            argv_repr(argv, cmd, sizeof cmd);
            fail("Command '%s' timed out after %d seconds", cmd, timeout_s);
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

/* subprocess.run(..., check=True): non-zero status becomes an error. */
static int run_checked(const char *const *argv, int timeout_s, enum run_mode mode, struct capture *cap)
{
    int rc = run(argv, timeout_s, mode, cap);
    if (rc == RUN_FAILED)
        return -1;
    if (rc == 0)
        return 0;
    char cmd[512];
    argv_repr(argv, cmd, sizeof cmd);
    if (rc < 0) {
        const char *abbrev = sigabbrev_np(-rc);
        return fail("Command '%s' died with <Signals.SIG%s: %d>.", cmd, abbrev ? abbrev : "?", -rc);
    }
    return fail("Command '%s' returned non-zero exit status %d.", cmd, rc);
}

static void dry_print(const char *const *argv)
{
    fputs("dry-run:", stdout);
    for (int i = 0; argv[i]; i++)
        printf(" %s", argv[i]);
    putchar('\n');
    fflush(stdout);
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

/* Path.read_text(); *truncated is set when the file did not fit. */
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

static int touch(const char *path)
{
    if (g_dry_run) {
        printf("dry-run: touch %s\n", path);
        fflush(stdout);
        return 0;
    }
    if (utimensat(AT_FDCWD, path, NULL, 0) == 0)
        return 0;
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0)
        return fail_os(errno, path);
    close(fd);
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

/* ------------------------------------------------------------------ pactl */

#define MAX_SINKS 128
#define MAX_INPUTS 512

struct sink {
    const char *index, *name;
};

struct sinks {
    int n;
    struct sink s[MAX_SINKS];
};

static char g_sinks_buf[65536];
static char g_inputs_buf[65536];
static char g_default_buf[1024];

/* Cut one tab-separated field in place; returns the start of the next one. */
static char *cut_field(char *s)
{
    char *tab = strchr(s, '\t');
    if (!tab)
        return NULL;
    *tab = '\0';
    return tab + 1;
}

/* Split `text` into lines in place; calls fn(line, ctx) for each. */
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
        return fail("more than %d audio sinks", MAX_SINKS);
    out->s[out->n++] = (struct sink){.index = line, .name = name};
    return 0;
}

static int parse_sinks(char *text, struct sinks *out)
{
    out->n = 0;
    return for_each_line(py_strip(text), sink_row, out);
}

static const char *sink_index(const struct sinks *s, const char *name)
{
    for (int i = 0; name && i < s->n; i++)
        if (strcmp(s->s[i].name, name) == 0)
            return s->s[i].index;
    return NULL;
}

static int capture_pactl(const char *const *argv, char *buf, size_t cap, char **out)
{
    struct capture c = {.buf = buf, .cap = cap};
    if (run_checked(argv, PACTL_TIMEOUT, RUN_CAPTURE, &c) < 0)
        return -1;
    if (c.truncated)
        return fail("pactl output exceeds %zu bytes", cap - 1);
    *out = py_strip(buf);
    return 0;
}

static int load_sinks(struct sinks *out)
{
    static const char *const argv[] = {"pactl", "list", "short", "sinks", NULL};
    char *text;
    if (capture_pactl(argv, g_sinks_buf, sizeof g_sinks_buf, &text) < 0)
        return -1;
    return parse_sinks(text, out);
}

static int default_sink(char **out)
{
    static const char *const argv[] = {"pactl", "get-default-sink", NULL};
    return capture_pactl(argv, g_default_buf, sizeof g_default_buf, out);
}

/* A state-changing pactl call (output captured and discarded, as before). */
static int pactl_change(const char *const *argv)
{
    if (g_dry_run) {
        dry_print(argv);
        return 0;
    }
    return run_checked(argv, PACTL_TIMEOUT, RUN_QUIET, NULL);
}

struct input_rows {
    int n;
    const char *index[MAX_INPUTS], *sink[MAX_INPUTS];
};

static int input_row(char *line, void *ctx)
{
    struct input_rows *rows = ctx;
    char *sink = cut_field(line);
    if (!sink)
        return 0;
    cut_field(sink);
    if (rows->n == MAX_INPUTS)
        return fail("more than %d audio streams", MAX_INPUTS);
    rows->index[rows->n] = line;
    rows->sink[rows->n++] = sink;
    return 0;
}

static struct input_rows g_inputs;

/* Move every stream that is not on target_index to target. */
static int route_inputs(const char *target, const char *target_index)
{
    static const char *const argv[] = {"pactl", "list", "short", "sink-inputs", NULL};
    char *text;
    if (capture_pactl(argv, g_inputs_buf, sizeof g_inputs_buf, &text) < 0)
        return -1;
    g_inputs.n = 0;
    if (for_each_line(text, input_row, &g_inputs) < 0)
        return -1;
    for (int i = 0; i < g_inputs.n; i++) {
        if (strcmp(g_inputs.sink[i], target_index) == 0)
            continue;
        const char *move[] = {"pactl", "move-sink-input", g_inputs.index[i], target, NULL};
        if (pactl_change(move) < 0)
            return -1;
    }
    return 0;
}

static const char *first_sink_with_prefix(const struct sinks *s, const char *prefix)
{
    for (int i = 0; i < s->n; i++)
        if (strncmp(s->s[i].name, prefix, strlen(prefix)) == 0)
            return s->s[i].name;
    return NULL;
}

static const char *first_sink_containing(const struct sinks *s, const char *needle)
{
    for (int i = 0; i < s->n; i++)
        if (strstr(s->s[i].name, needle))
            return s->s[i].name;
    return NULL;
}

/* ------------------------------------------------------------ subcommands */

static struct sinks g_sinks;

static int projector(void)
{
    if (load_sinks(&g_sinks) < 0)
        return -1;
    const char *target = first_sink_with_prefix(&g_sinks, MIRACAST_PREFIX);
    if (!target)
        return 0;
    char *current;
    if (default_sink(&current) < 0)
        return -1;
    bool differs = strcmp(current, target) != 0;
    if (!path_exists(P.saved) && differs) {
        char line[sizeof g_default_buf + 1];
        snprintf(line, sizeof line, "%s\n", current);
        if (write_text(P.saved, line) < 0)
            return -1;
    }
    if (differs) {
        const char *set[] = {"pactl", "set-default-sink", target, NULL};
        if (pactl_change(set) < 0)
            return -1;
    }
    return route_inputs(target, sink_index(&g_sinks, target));
}

/* pid from the feeder pid file (Python int(text.strip())); false if invalid. */
static bool feeder_pid(long *pid)
{
    char buf[64];
    bool truncated;
    char *e;
    if (read_text(P.feeder_pid, buf, sizeof buf, &truncated) < 0 || truncated)
        return false;
    char *s = py_strip(buf);
    errno = 0;
    long v = strtol(s, &e, 10);
    if (e == s || *e || errno)
        return false;
    *pid = v;
    return true;
}

static bool cmdline_has_all(const char *path, const char *const *needles)
{
    static char buf[65536];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t len = 0;
    ssize_t n;
    while (len + 1 < sizeof buf && (n = read(fd, buf + len, sizeof buf - 1 - len)) != 0) {
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return false;
        }
        len += (size_t)n;
    }
    close(fd);
    for (; *needles; needles++)
        if (!memmem(buf, len, *needles, strlen(*needles)))
            return false;
    return true;
}

static bool feeder_running(void)
{
    static const char *const needles[] = {"gst-launch-1.0", "audiotestsrc", "wave=silence",
                                          MIRACAST_PREFIX, NULL};
    long pid;
    char path[PATH_MAX];
    if (!feeder_pid(&pid))
        return false;
    snprintf(path, sizeof path, "%s/%ld/cmdline", P.proc, pid);
    return cmdline_has_all(path, needles);
}

static int restore(void)
{
    char *current;
    if (default_sink(&current) < 0)
        return -1;
    bool saved = path_exists(P.saved);
    if (!saved && strncmp(current, MIRACAST_PREFIX, strlen(MIRACAST_PREFIX)) != 0)
        return 0;
    if (load_sinks(&g_sinks) < 0)
        return -1;
    char prev_buf[1024];
    const char *previous = NULL;
    if (path_exists(P.saved)) {
        bool truncated;
        if (read_text(P.saved, prev_buf, sizeof prev_buf, &truncated) < 0)
            return -1;
        previous = truncated ? "" : py_strip(prev_buf);
    }
    const char *target = sink_index(&g_sinks, previous) ? previous
                                                         : first_sink_containing(&g_sinks, SPEAKER_MARK);
    if (!target)
        return 0;
    if (strcmp(current, target) != 0) {
        const char *set[] = {"pactl", "set-default-sink", target, NULL};
        if (pactl_change(set) < 0)
            return -1;
    }
    if (route_inputs(target, sink_index(&g_sinks, target)) < 0)
        return -1;
    return unlink_missing_ok(P.saved);
}

static int start_feeder(const char *target)
{
    char device[sizeof "device=" + 1024]; /* sink names are at most 1023 bytes here */
    snprintf(device, sizeof device, "device=%s", target);
    const char *argv[] = {"gst-launch-1.0", "-q", "audiotestsrc", "wave=silence", "is-live=true",
                          "!", "audio/x-raw,rate=48000,channels=2", "!", "pulsesink", device, NULL};
    if (g_dry_run) {
        dry_print(argv);
        return write_text(P.feeder_pid, "<feeder pid>\n");
    }
    pid_t pid;
    int err = posix_spawnp(&pid, argv[0], &g_fa_detached, &g_attr_detached, (char *const *)argv,
                           environ);
    if (err)
        return fail_os(err, argv[0]);
    char line[32];
    snprintf(line, sizeof line, "%ld\n", (long)pid);
    return write_text(P.feeder_pid, line);
}

static int enable(void)
{
    long long deadline = now_ms() + ENABLE_TIMEOUT_MS;
    const char *target;
    for (;;) {
        if (load_sinks(&g_sinks) < 0)
            return -1;
        target = first_sink_with_prefix(&g_sinks, MIRACAST_PREFIX);
        if (target)
            break;
        if (now_ms() >= deadline)
            return fail("The projector audio sink did not appear");
        sleep_ms(ENABLE_POLL_MS);
    }
    char name[1024];
    snprintf(name, sizeof name, "%s", target); /* projector() reloads g_sinks */
    const char *volume[] = {"pactl", "set-sink-volume", name, "100%", NULL};
    if (pactl_change(volume) < 0 || projector() < 0)
        return -1;
    if (!feeder_running()) {
        if (unlink_missing_ok(P.feeder_pid) < 0 || start_feeder(name) < 0)
            return -1;
    }
    return touch(P.mode);
}

static int disable(void)
{
    if (unlink_missing_ok(P.mode) < 0)
        return -1;
    long pid;
    if (feeder_running() && feeder_pid(&pid)) {
        if (g_dry_run)
            printf("dry-run: killpg %ld SIGTERM\n", pid);
        else if (pid > 0 && pid <= INT_MAX)
            killpg((pid_t)pid, SIGTERM); /* errors ignored, as before */
    }
    if (unlink_missing_ok(P.feeder_pid) < 0)
        return -1;
    return restore();
}

static int claw_main(int argc, char **argv)
{
    const char *dry = getenv("CLAW_DRY_RUN");
    g_dry_run = dry && *dry && strcmp(dry, "0") != 0;
    if (runtime_init() < 0) {
        fprintf(stderr, "[Errno %d] %s\n", errno, strerror(errno));
        return 1;
    }
    int rc;
    if (argc == 2 && strcmp(argv[1], "projector") == 0)
        rc = projector();
    else if (argc == 2 && strcmp(argv[1], "restore") == 0)
        rc = restore();
    else if (argc == 2 && strcmp(argv[1], "enable") == 0)
        rc = enable();
    else if (argc == 2 && strcmp(argv[1], "disable") == 0)
        rc = disable();
    else {
        fputs(USAGE "\n", stderr);
        return 1;
    }
    fflush(stdout);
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
