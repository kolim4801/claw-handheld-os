/* claw-screencast-backend - connect to a Miracast sink while keeping the themed Claw controls.
 *
 * C17/libc replacement for ~/.local/bin/claw-screencast-backend (Python, kept in
 * services/reference/) with the same command line and effects:
 *   claw-screencast-backend connect NAME | stop | restore
 *   exit 0 on success; otherwise the Python error text on stderr and exit 1.
 *
 * connect starts gnome-network-displays (argv[0] "gnome-network-displays", own session, output
 * appended to ~/.local/state/claw/screencast.log, NAME only in CLAW_MIRACAST_AUTOCONNECT), turns
 * the cast audio on and waits up to 30 s for NetworkManager's wifi-p2p device; on failure it
 * stops again. stop turns the cast audio off, ends gnome-network-displays and restores the
 * panel; restore additionally restores the display layout. Helpers keep the Python's argv,
 * environment, inherited stdout/stderr and timeouts; no shell is involved.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>

extern char **environ;

/* Overridable so the tests can point them at stubs. */
#ifndef LOG_PATH
#define LOG_PATH "/home/claw/.local/state/claw/screencast.log"
#endif
#ifndef GND_PATH
#define GND_PATH "/opt/claw-miracast/bin/gnome-network-displays"
#endif
#ifndef AUDIO_PATH
#define AUDIO_PATH "/home/claw/.local/bin/claw-audio-output"
#endif
#ifndef DISPLAY_OUTPUT_PATH
#define DISPLAY_OUTPUT_PATH "/opt/claw-sdl-launcher/services/build/claw-display-output"
#endif
#ifndef MIRACAST_PANEL_STATE
#define MIRACAST_PANEL_STATE "/run/claw-miracast-original-brightness"
#endif
#ifndef P2P_WAIT
#define P2P_WAIT 30.0
#endif

#define GND_PATTERN "^gnome-network-displays$"
enum { CAPTURE_LIMIT = 1 << 20 };

static const char USAGE[] = "usage: claw-screencast-backend.py connect NAME | stop | restore\n";

/* ----------------------------------------------------------------------------- errors */

static char g_err[1024]; /* text of the pending Python exception */

__attribute__((format(printf, 1, 2))) static int fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
    return -1;
}

/* str(list_of_str) for the fixed ASCII argv this program runs. */
static void argv_repr(char *out, size_t size, const char *const argv[])
{
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; argv[i] && n < size; i++)
        n += (size_t)snprintf(out + n, size - n, "%s'%s'", i ? ", " : "[", argv[i]);
    if (n < size) snprintf(out + n, size - n, "]");
}

/* OSError: "[Errno N] text: 'filename'" */
static int fail_os(int code, const char *filename)
{
    return fail("[Errno %d] %s: '%s'", code, strerror(code), filename);
}

static const char *signal_name(int sig)
{
    static const char *const names[] = {
        NULL, "SIGHUP", "SIGINT", "SIGQUIT", "SIGILL", "SIGTRAP", "SIGABRT", "SIGBUS", "SIGFPE",
        "SIGKILL", "SIGUSR1", "SIGSEGV", "SIGUSR2", "SIGPIPE", "SIGALRM", "SIGTERM", "SIGSTKFLT",
        "SIGCHLD", "SIGCONT", "SIGSTOP", "SIGTSTP", "SIGTTIN", "SIGTTOU", "SIGURG", "SIGXCPU",
        "SIGXFSZ", "SIGVTALRM", "SIGPROF", "SIGWINCH", "SIGIO", "SIGPWR", "SIGSYS",
    };
    if (sig > 0 && sig < (int)(sizeof names / sizeof *names)) return names[sig];
    if (sig == SIGRTMIN) return "SIGRTMIN";
    if (sig == SIGRTMAX) return "SIGRTMAX";
    return NULL;
}

/* subprocess.CalledProcessError.__str__ */
static int fail_status(const char *const argv[], int code)
{
    char cmd[768];
    argv_repr(cmd, sizeof cmd, argv);
    if (code < 0) {
        const char *name = signal_name(-code);
        if (name) return fail("Command '%s' died with <Signals.%s: %d>.", cmd, name, -code);
        return fail("Command '%s' died with unknown signal %d.", cmd, -code);
    }
    return fail("Command '%s' returned non-zero exit status %d.", cmd, code);
}

/* subprocess.TimeoutExpired.__str__ */
static int fail_timeout(const char *const argv[], int timeout)
{
    char cmd[768];
    argv_repr(cmd, sizeof cmd, argv);
    return fail("Command '%s' timed out after %d seconds", cmd, timeout);
}

/* ------------------------------------------------------------------------------- time */

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void pause_for(double seconds)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    long long ns = (long long)(seconds * 1e9);
    t.tv_sec += (time_t)(ns / 1000000000);
    t.tv_nsec += (long)(ns % 1000000000);
    if (t.tv_nsec >= 1000000000) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000;
    }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {}
}

static int ms_until(double deadline)
{
    double left = (deadline - now()) * 1000.0;
    if (!(left > 0)) return 0;
    int ms = (int)left;
    return ms < left ? ms + 1 : ms;
}

/* ------------------------------------------------------------------------ child processes */

enum { INHERIT = -1, DEVNULL = -2, CAPTURE = -3 };

typedef struct {
    int out;      /* INHERIT, DEVNULL, CAPTURE (stdout and stderr) or a descriptor (stdout+stderr) */
    int timeout;  /* seconds, 0 = wait forever */
    bool check;   /* non-zero status is an error */
    bool session; /* start_new_session */
    bool detach;  /* Popen without wait */
    const char *path;   /* executable (else argv[0] through PATH) */
    char *const *envp;  /* NULL: inherit */
} spec;

/* Keeps 0-2 free for dup2 even if this process was started without them. */
static int fd_high(int fd)
{
    if (fd < 0 || fd > 2) return fd;
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return high;
}

static int spawn(const spec *s, const char *const argv[], int in, int out, int err, pid_t *pid)
{
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    sigset_t defaults;
    short flags = POSIX_SPAWN_SETSIGDEF;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    if (in >= 0) posix_spawn_file_actions_adddup2(&fa, in, STDIN_FILENO);
    if (out >= 0) posix_spawn_file_actions_adddup2(&fa, out, STDOUT_FILENO);
    if (err >= 0) posix_spawn_file_actions_adddup2(&fa, err, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3); /* close_fds=True */
    sigemptyset(&defaults);                            /* restore_signals=True */
    sigaddset(&defaults, SIGPIPE);
    sigaddset(&defaults, SIGXFSZ);
    posix_spawnattr_setsigdefault(&at, &defaults);
    if (s->session) flags |= POSIX_SPAWN_SETSID;
    posix_spawnattr_setflags(&at, flags);
    char *const *envp = s->envp ? s->envp : environ;
    int e = s->path ? posix_spawn(pid, s->path, &fa, &at, (char *const *)argv, envp)
                    : posix_spawnp(pid, argv[0], &fa, &at, (char *const *)argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    return e ? fail_os(e, s->path ? s->path : argv[0]) : 0;
}

/* Waits for the child until the deadline (0 = forever); false on timeout. */
static bool wait_until(pid_t pid, double deadline, int *status)
{
    if (!deadline) {
        while (waitpid(pid, status, 0) < 0)
            if (errno != EINTR) {
                *status = 0; /* reaped elsewhere: CPython reports returncode 0 */
                return true;
            }
        return true;
    }
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    bool done = false;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) {
            if (r < 0) *status = 0;
            done = true;
            break;
        }
        int ms = ms_until(deadline);
        if (!ms) break;
        if (pidfd >= 0) {
            struct pollfd p = { pidfd, POLLIN, 0 };
            poll(&p, 1, ms);
        } else {
            pause_for(ms < 50 ? ms / 1000.0 : 0.05);
        }
    }
    if (pidfd >= 0) close(pidfd);
    return done;
}

static void close_pair(int p[2])
{
    if (p[0] >= 0) close(p[0]);
    if (p[1] >= 0) close(p[1]);
    p[0] = p[1] = -1;
}

/* bytes.decode('utf-8') strictly: the UnicodeDecodeError text on failure. */
static int decode_check(const char *p, size_t n)
{
    static const char *const reason[] = { "invalid start byte", "invalid continuation byte",
                                          "unexpected end of data" };
    const unsigned char *s = (const unsigned char *)p;
    for (size_t i = 0; i < n;) {
        unsigned c = s[i], lo = 0x80, hi = 0xBF;
        size_t need;
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) need = 1;
        else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            if (c == 0xE0) lo = 0xA0;
            else if (c == 0xED) hi = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            if (c == 0xF0) lo = 0x90;
            else if (c == 0xF4) hi = 0x8F;
        } else {
            return fail("'utf-8' codec can't decode byte 0x%02x in position %zu: %s", c, i, reason[0]);
        }
        size_t k = 1;
        int why = -1;
        for (; k <= need; k++) {
            if (i + k >= n) {
                why = 2;
                break;
            }
            if (s[i + k] < lo || s[i + k] > hi) {
                why = 1;
                break;
            }
            lo = 0x80;
            hi = 0xBF;
        }
        if (why < 0) {
            i += need + 1;
            continue;
        }
        if (k == 1)
            return fail("'utf-8' codec can't decode byte 0x%02x in position %zu: %s", c, i, reason[why]);
        return fail("'utf-8' codec can't decode bytes in position %zu-%zu: %s", i, i + k - 1, reason[why]);
    }
    return 0;
}

typedef struct { char *p; size_t n; } text;

/* subprocess.run(argv, ...) / Popen(argv, ...). *code receives the returncode. */
static int run(const spec *s, const char *const argv[], int *code, text *captured)
{
    int devnull = -1, pout[2] = { -1, -1 }, perr[2] = { -1, -1 };
    int in = -1, out = -1, err = -1;
    if (s->out == DEVNULL || s->detach) {
        devnull = fd_high(open("/dev/null", O_RDWR | O_CLOEXEC));
        if (devnull < 0) return fail_os(errno, "/dev/null");
    }
    if (s->out == DEVNULL) out = devnull;
    if (s->detach) in = devnull;
    if (s->out >= 0) out = err = s->out;
    if (s->out == CAPTURE) {
        if (pipe2(pout, O_CLOEXEC) || pipe2(perr, O_CLOEXEC)) {
            int e = errno;
            close_pair(pout);
            close_pair(perr);
            return fail("[Errno %d] %s", e, strerror(e));
        }
        for (int i = 0; i < 2; i++) {
            pout[i] = fd_high(pout[i]);
            perr[i] = fd_high(perr[i]);
        }
        out = pout[1];
        err = perr[1];
    }
    pid_t pid;
    int rc = spawn(s, argv, in, out, err, &pid);
    if (devnull >= 0) close(devnull);
    if (pout[1] >= 0) close(pout[1]);
    if (perr[1] >= 0) close(perr[1]);
    pout[1] = perr[1] = -1;
    if (rc) {
        close_pair(pout);
        close_pair(perr);
        return -1;
    }
    if (s->detach) return 0;
    double deadline = s->timeout ? now() + s->timeout : 0;
    bool expired = false;
    size_t got[2] = { 0, 0 };
    char *data[2] = { NULL, NULL };
    if (s->out == CAPTURE) {
        struct pollfd fds[2] = { { pout[0], POLLIN, 0 }, { perr[0], POLLIN, 0 } };
        char chunk[16384];
        while (fds[0].fd >= 0 || fds[1].fd >= 0) {
            int ms = deadline ? ms_until(deadline) : -1;
            if (!ms) {
                expired = true;
                break;
            }
            int k = poll(fds, 2, ms);
            if (k < 0 && errno != EINTR) {
                expired = true;
                break;
            }
            for (int i = 0; k > 0 && i < 2; i++) {
                if (fds[i].fd < 0 || !fds[i].revents) continue;
                ssize_t n = read(fds[i].fd, chunk, sizeof chunk);
                if (n > 0) {
                    size_t keep = (size_t)n;
                    if (keep > CAPTURE_LIMIT - got[i]) keep = CAPTURE_LIMIT - got[i];
                    char *grown = keep ? realloc(data[i], got[i] + keep + 1) : data[i];
                    if (keep && !grown) {
                        expired = true; /* out of memory: give up like a timeout */
                        break;
                    }
                    data[i] = grown;
                    if (keep) memcpy(data[i] + got[i], chunk, keep);
                    got[i] += keep;
                } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                    close(fds[i].fd);
                    fds[i].fd = -1;
                }
            }
        }
        for (int i = 0; i < 2; i++)
            if (fds[i].fd >= 0) close(fds[i].fd);
    }
    int status = 0;
    if (expired || !wait_until(pid, deadline, &status)) {
        kill(pid, SIGKILL); /* TimeoutExpired: kill(), wait(), raise */
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        free(data[0]);
        free(data[1]);
        return fail_timeout(argv, s->timeout);
    }
    *code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : 0;
    /* text=True: both streams are decoded (stdout first) before the status is checked */
    bool bad = s->out == CAPTURE && (decode_check(data[0], got[0]) || decode_check(data[1], got[1]));
    free(data[1]);
    if (captured && !bad) {
        captured->p = data[0];
        captured->n = got[0];
    } else {
        free(data[0]);
    }
    if (bad) return -1;
    if (s->check && *code) return fail_status(argv, *code);
    return 0;
}

/* ---------------------------------------------------------------------------- helpers */

static char uid_text[16];

/* {**os.environ, 'LC_ALL': 'C'}: replaced in place, else appended. */
static char **env_lc_all_c(void)
{
    static char **env;
    if (env) return env;
    size_t n = 0;
    while (environ[n]) n++;
    env = calloc(n + 2, sizeof *env);
    if (!env) return environ;
    size_t k = 0;
    bool set = false;
    for (size_t i = 0; i < n; i++) {
        if (!strncmp(environ[i], "LC_ALL=", 7)) {
            if (!set) env[k++] = (char *)"LC_ALL=C";
            set = true;
        } else {
            env[k++] = environ[i];
        }
    }
    if (!set) env[k++] = (char *)"LC_ALL=C";
    env[k] = NULL;
    return env;
}

/* line.split(":")[1:] == ["wifi-p2p", "connected"] */
static bool p2p_line(const char *p, size_t n)
{
    const char *first = memchr(p, ':', n);
    if (!first) return false;
    const char *rest = first + 1, *end = p + n;
    const char *second = memchr(rest, ':', (size_t)(end - rest));
    if (!second || memchr(second + 1, ':', (size_t)(end - second - 1))) return false;
    return (size_t)(second - rest) == 8 && !memcmp(rest, "wifi-p2p", 8) &&
           (size_t)(end - second - 1) == 9 && !memcmp(second + 1, "connected", 9);
}

/* Length of the str.splitlines() line break at p (after universal newline translation). */
static size_t line_break(const unsigned char *p, size_t n)
{
    if (*p == '\n' || *p == '\v' || *p == '\f' || (*p >= 0x1C && *p <= 0x1E)) return 1;
    if (n >= 2 && p[0] == 0xC2 && p[1] == 0x85) return 2;
    if (n >= 3 && p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0xA8 || p[2] == 0xA9)) return 3;
    return 0;
}

static int p2p_connected(bool *connected)
{
    static const char *const argv[] = { "nmcli", "-t", "-f", "DEVICE,TYPE,STATE", "device",
                                        "status", NULL };
    spec s = { .out = CAPTURE, .timeout = 5, .check = true, .envp = env_lc_all_c() };
    text out = { 0 };
    int code;
    if (run(&s, argv, &code, &out)) {
        free(out.p);
        return -1;
    }
    /* text mode: \r\n and \r become \n, then splitlines() */
    size_t m = 0;
    for (size_t i = 0; i < out.n; i++) {
        if (out.p[i] == '\r') {
            out.p[m++] = '\n';
            if (i + 1 < out.n && out.p[i + 1] == '\n') i++;
        } else {
            out.p[m++] = out.p[i];
        }
    }
    *connected = false;
    size_t start = 0;
    for (size_t i = 0; i < m && !*connected;) {
        size_t brk = line_break((const unsigned char *)out.p + i, m - i);
        if (!brk) {
            i++;
            continue;
        }
        *connected = p2p_line(out.p + start, i - start);
        i += brk;
        start = i;
    }
    if (!*connected && start < m) *connected = p2p_line(out.p + start, m - start);
    free(out.p);
    return 0;
}

static int wait_for_p2p(double timeout)
{
    double deadline = now() + timeout;
    while (now() < deadline) {
        bool connected;
        if (p2p_connected(&connected)) return -1;
        if (connected) return 0;
        pause_for(0.25);
    }
    return fail("Projector did not establish Wi-Fi Direct");
}

static int gnd_running(bool *running)
{
    const char *argv[] = { "pgrep", "-u", uid_text, "-f", GND_PATTERN, NULL };
    spec s = { .out = DEVNULL };
    int code;
    if (run(&s, argv, &code, NULL)) return -1;
    *running = code == 0;
    return 0;
}

static int stop(void)
{
    const char *audio[] = { AUDIO_PATH, "disable", NULL };
    const char *term[] = { "pkill", "-u", uid_text, "-f", GND_PATTERN, NULL };
    const char *kill9[] = { "pkill", "-9", "-u", uid_text, "-f", GND_PATTERN, NULL };
    spec checked8 = { .out = INHERIT, .timeout = 8, .check = true };
    spec plain = { .out = INHERIT };
    int code;
    bool running;
    if (run(&checked8, audio, &code, NULL) || run(&plain, term, &code, NULL)) return -1;
    double deadline = now() + 2;
    for (;;) {
        if (gnd_running(&running)) return -1;
        if (!running || !(now() < deadline)) break;
        pause_for(0.1);
    }
    if (gnd_running(&running)) return -1;
    if (running && run(&plain, kill9, &code, NULL)) return -1;
    /* The root panel watcher restores brightness when the cast process exits. */
    deadline = now() + 3;
    while (access(MIRACAST_PANEL_STATE, F_OK) == 0 && now() < deadline)
        pause_for(0.1);
    if (access(MIRACAST_PANEL_STATE, F_OK) == 0)
        return fail("Waiting for the cast panel to restore its brightness timed out");
    return errno == ENOENT ? 0 : fail_os(errno, MIRACAST_PANEL_STATE);
}

/* os.makedirs(path, exist_ok=True); returns the errno of the failure (g_err set) or 0. */
static int make_dirs(char *path)
{
    struct stat st;
    char *slash = strrchr(path, '/');
    if (slash && slash != path && slash[1]) {
        *slash = 0; /* head: created first unless it exists; FileExistsError is ignored */
        int e = stat(path, &st) ? make_dirs(path) : 0;
        *slash = '/';
        if (e && e != EEXIST) return e;
    }
    if (!mkdir(path, 0777)) return 0;
    int e = errno;
    if (!stat(path, &st) && S_ISDIR(st.st_mode)) return 0;
    fail_os(e, path);
    return e;
}

/* os.environ.copy() with the cast settings, in Python's dictionary order. */
static char **cast_env(const char *name)
{
    static const char *const set[] = { "GTK_THEME=Adwaita:dark", "G_MESSAGES_DEBUG=Gnd", NULL };
    static const char *const defaults[] = { "CLAW_MIRACAST_MODE=1080p30", "CLAW_MIRACAST_LATENCY_MS=50",
                                            "CLAW_MIRACAST_VIDEO_KBIT=7500", "CLAW_MIRACAST_AAC_FAAC=1" };
    size_t n = 0;
    while (environ[n]) n++;
    char **env = calloc(n + 8, sizeof *env);
    size_t autoconnect = strlen("CLAW_MIRACAST_AUTOCONNECT=") + strlen(name) + 1;
    char *entry = malloc(autoconnect);
    if (!env || !entry) {
        free(env);
        free(entry);
        return NULL;
    }
    snprintf(entry, autoconnect, "CLAW_MIRACAST_AUTOCONNECT=%s", name);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) { /* os.environ: entries with '=', first occurrence wins */
        const char *eq = strchr(environ[i], '=');
        if (!eq || eq == environ[i]) continue;
        size_t len = (size_t)(eq - environ[i]) + 1;
        bool seen = false;
        for (size_t j = 0; j < k && !seen; j++) seen = !strncmp(env[j], environ[i], len);
        if (!seen) env[k++] = environ[i];
    }
    const char *assign[3] = { set[0], set[1], entry };
    for (size_t a = 0; a < 3; a++) { /* env[key] = value */
        size_t len = (size_t)(strchr(assign[a], '=') - assign[a]) + 1, j = 0;
        while (j < k && strncmp(env[j], assign[a], len)) j++;
        env[j] = (char *)assign[a];
        if (j == k) k++;
    }
    for (size_t d = 0; d < 4; d++) { /* env.setdefault(key, value) */
        size_t len = (size_t)(strchr(defaults[d], '=') - defaults[d]) + 1, j = 0;
        while (j < k && strncmp(env[j], defaults[d], len)) j++;
        if (j == k) env[k++] = (char *)defaults[d];
    }
    for (size_t j = 0; j < k;) { /* env.pop(key, None) */
        if (!strncmp(env[j], "CLAW_MIRACAST_WITH_AUDIO=", 25) || !strncmp(env[j], "CLAW_MIRACAST_NO_AUDIO=", 23)) {
            memmove(env + j, env + j + 1, (k - j) * sizeof *env);
            k--;
        } else {
            j++;
        }
    }
    env[k] = NULL;
    return env;
}

static int launch_gnd(const char *name)
{
    bool running;
    if (gnd_running(&running)) return -1;
    if (running) {
        if (stop()) return -1;
        double deadline = now() + 3;
        for (;;) {
            if (gnd_running(&running)) return -1;
            if (!running || !(now() < deadline)) break;
            pause_for(0.1);
        }
    }
    char dir[4096];
    snprintf(dir, sizeof dir, "%s", LOG_PATH);
    char *slash = strrchr(dir, '/');
    if (slash) *slash = 0;
    if (*dir && make_dirs(dir)) return -1;
    char **env = cast_env(name);
    if (!env) return fail("[Errno %d] %s", ENOMEM, strerror(ENOMEM));
    int log = fd_high(open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666));
    if (log < 0) {
        int e = errno;
        free(env);
        return fail_os(e, LOG_PATH);
    }
    struct stat st;
    const char *argv[] = { "gnome-network-displays", NULL };
    spec s = { .out = log, .detach = true, .session = true, .envp = env,
               .path = !stat(GND_PATH, &st) && S_ISREG(st.st_mode) ? GND_PATH : NULL };
    int code;
    int rc = run(&s, argv, &code, NULL);
    close(log);
    free(env);
    return rc;
}

static int connect_sink(const char *name)
{
    const char *audio[] = { AUDIO_PATH, "enable", NULL };
    spec checked24 = { .out = INHERIT, .timeout = 24, .check = true };
    int code;
    if (launch_gnd(name)) return -1;
    if (run(&checked24, audio, &code, NULL) || wait_for_p2p(P2P_WAIT)) {
        char error[sizeof g_err];
        memcpy(error, g_err, sizeof error);
        if (stop()) return -1; /* an error while stopping replaces the original one */
        memcpy(g_err, error, sizeof g_err);
        return -1;
    }
    return 0;
}

static int restore(void)
{
    const char *argv[] = { DISPLAY_OUTPUT_PATH, "restore", NULL };
    spec checked8 = { .out = INHERIT, .timeout = 8, .check = true };
    int code;
    return stop() || run(&checked8, argv, &code, NULL) ? -1 : 0;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN); /* like CPython; children get the defaults back */
    signal(SIGXFSZ, SIG_IGN);
    snprintf(uid_text, sizeof uid_text, "%u", (unsigned)getuid());
    int rc;
    if (argc == 3 && !strcmp(argv[1], "connect")) rc = connect_sink(argv[2]);
    else if (argc == 2 && !strcmp(argv[1], "stop")) rc = stop();
    else if (argc == 2 && !strcmp(argv[1], "restore")) rc = restore();
    else {
        fputs(USAGE, stderr);
        return 1;
    }
    if (!rc) return 0;
    fprintf(stderr, "%s\n", g_err);
    return 1;
}
