/* claw-game-session: hold the shared gameplay admission gate for one game (C port of the
 * Python ~/.local/bin/claw-game-session).
 *
 *   claw-game-session -- command [arguments...]
 *
 * Game wrappers re-exec themselves through it before any setup:
 *   exec /home/claw/.local/bin/claw-game-session -- "$0" --claw-gate-admitted "$@"
 *
 * Takes a shared flock(2) on /run/claw-gameplay-update.lock (claw-auto-update takes it
 * exclusively, non-blocking, before updating) and keeps it, on a close-on-exec descriptor the
 * game never inherits, until the command's group has no live members. While an update holds the
 * gate it prints one waiting line and blocks.  The command runs in its own session with all
 * other descriptors closed; the first TERM/INT is forwarded once to its process group.
 *
 * Exit status: the command's status (128+N when it was killed by signal N), 128+signal after
 * a TERM/INT (also while waiting for the gate), 1 when the gate or the command is unavailable
 * ("Game session unavailable: ..." on stderr), 120 when the waiting line cannot be written
 * (Python's failed final stdout flush), 2 for usage errors.
 *
 * Test hook: CLAW_GAMEPLAY_GATE replaces the gate path.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include "close-from.h"
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include "group-workers.h"
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define GATE "/run/claw-gameplay-update.lock"

static volatile sig_atomic_t received;          /* first TERM/INT */
static volatile sig_atomic_t gate_waiting = -1; /* gate descriptor while flock blocks */
static sigset_t base_mask, cancel_mask;
static bool stdout_open;                        /* Python's sys.stdout is None otherwise */
static volatile sig_atomic_t write_alarm;

static void on_write_alarm(int sig)
{
    (void)sig;
    write_alarm = 1;
}

static void on_signal(int sig)
{
    int saved = errno;
    if (!received) received = sig;
    int fd = gate_waiting;
    if (fd >= 0) {   /* abort a blocking flock, including one about to start */
        gate_waiting = -1;
        close(fd);
    }
    errno = saved;
}

static bool write_all(int fd, const char *s, size_t n)
{
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return false;
        s += w;
        n -= (size_t)w;
    }
    return true;
}

struct text { char s[8192]; size_t n; };

static void put(struct text *t, const char *s, size_t n)
{
    if (n > sizeof t->s - t->n) n = sizeof t->s - t->n;
    memcpy(t->s + t->n, s, n);
    t->n += n;
}
static void puts_(struct text *t, const char *s) { put(t, s, strlen(s)); }

static bool utf8_char(const unsigned char *p, size_t len)
{
    for (size_t k = 1; k < len; k++) {
        if ((p[k] & 0xc0) != 0x80) return false;
        if (k == 1 && ((p[0] == 0xe0 && p[1] < 0xa0) || (p[0] == 0xed && p[1] > 0x9f) ||
                       (p[0] == 0xf0 && p[1] < 0x90) || (p[0] == 0xf4 && p[1] > 0x8f))) return false;
    }
    return true;
}

static bool printable(uint32_t c)
{
    return !(c < 0x20 || (c >= 0x7f && c <= 0xa0) || c == 0xad || (c >= 0xd800 && c <= 0xdfff) ||
             c == 0x1680 || (c >= 0x2000 && c <= 0x200f) || (c >= 0x2028 && c <= 0x202f) ||
             (c >= 0x205f && c <= 0x2064) || c == 0x3000 || (c >= 0xe000 && c <= 0xf8ff) ||
             c == 0xfeff || (c >= 0xfff9 && c <= 0xfffb) || c >= 0xf0000);
}

/* repr() of a file name decoded with surrogateescape, as in str(OSError). */
static void put_repr(struct text *t, const char *s)
{
    char q = strchr(s, '\'') && !strchr(s, '"') ? '"' : '\'', esc[16];
    put(t, &q, 1);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        uint32_t c = *p;
        size_t len = 1;
        if (c >= 0x80) {
            len = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
            if (len && utf8_char(p, len)) {
                c = len == 2 ? c & 0x1f : len == 3 ? c & 0x0f : c & 0x07;
                for (size_t k = 1; k < len; k++) c = (c << 6) | (p[k] & 0x3f);
            } else {
                c = 0xdc00 + *p;
                len = 1;
            }
        }
        if (c == (uint32_t)q || c == '\\') { put(t, "\\", 1); put(t, (const char *)p, 1); }
        else if (c == '\t') puts_(t, "\\t");
        else if (c == '\n') puts_(t, "\\n");
        else if (c == '\r') puts_(t, "\\r");
        else if (printable(c)) put(t, (const char *)p, len);
        else {
            snprintf(esc, sizeof esc, c < 0x100 ? "\\x%02x" : c < 0x10000 ? "\\u%04x" : "\\U%08x", (unsigned)c);
            puts_(t, esc);
        }
        p += len;
    }
    put(t, &q, 1);
}

/* print('Game session unavailable: ' + str(OSError(err, strerror, filename))) */
static int unavailable(int err, const char *filename, const char *text)
{
    struct text t = {.n = 0};
    char number[16];
    puts_(&t, "Game session unavailable: ");
    if (text) puts_(&t, text);
    else {
        snprintf(number, sizeof number, "[Errno %d] ", err);
        puts_(&t, number);
        puts_(&t, strerror(err));
        if (filename) { puts_(&t, ": "); put_repr(&t, filename); }
    }
    put(&t, "\n", 1);
    write_all(STDERR_FILENO, t.s, t.n);
    return 1;
}

/* The OSError subclass Python raises for err. */
static const char *exception_name(int err)
{
    switch (err) {
    case EPIPE: case ESHUTDOWN: return "BrokenPipeError";
    case EAGAIN: case EALREADY: case EINPROGRESS: return "BlockingIOError";
    case ECONNRESET: return "ConnectionResetError";
    case EACCES: case EPERM: return "PermissionError";
    case EINTR: return "InterruptedError";
    case ETIMEDOUT: return "TimeoutError";
    default: return "OSError";
    }
}

/* print(..., flush=True) failed: report it like run_game() does, then like the interpreter,
 * whose final flush of the same buffered line fails again and turns the exit status to 120. */
static int stdout_failed(int err)
{
    struct text t = {.n = 0};
    char number[16];
    /* A full diagnostic pipe must not hold up the failure exit either. */
    struct pollfd diagnostic = {.fd = STDERR_FILENO, .events = POLLOUT};
    if (poll(&diagnostic, 1, 0) != 1 || diagnostic.revents != POLLOUT) return 120;
    unavailable(err, NULL, NULL);
    puts_(&t, "Exception ignored while flushing sys.stdout:\n");
    puts_(&t, exception_name(err));
    snprintf(number, sizeof number, ": [Errno %d] ", err);
    puts_(&t, number);
    puts_(&t, strerror(err));
    put(&t, "\n", 1);
    if (poll(&diagnostic, 1, 0) == 1 && diagnostic.revents == POLLOUT)
        write_all(STDERR_FILENO, t.s, t.n);
    return received ? 128 + received : 120;
}

static double monotonic(void);

static int print_waiting(int gate)
{
    static const char waiting_line[] = "Game session: waiting for the automatic update to finish\n";
    struct pollfd p[2] = {{.fd = STDOUT_FILENO, .events = POLLOUT}, {.fd = gate, .events = POLLIN}};
    size_t off = 0;
    while (off < sizeof waiting_line - 1) {
        if (received) return 128 + received;
        struct timespec slice = {.tv_nsec = 100000000};
        sigset_t orig_mask;
        if (sigprocmask(SIG_BLOCK, &cancel_mask, &orig_mask) < 0) return stdout_failed(errno);
        int rc = received ? -1 : ppoll(p, 1, &slice, &orig_mask);
        int err = errno;
        if (sigprocmask(SIG_SETMASK, &orig_mask, NULL) < 0) return stdout_failed(errno);
        if (received) return 128 + received;
        if (rc < 0 && err != EINTR) return stdout_failed(err);
        if (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return stdout_failed(EPIPE);
        if (flock(gate, LOCK_SH | LOCK_NB) == 0) return 1;
        if (!(p[0].revents & POLLOUT)) continue;
        struct sigaction alarm_action = {.sa_handler = on_write_alarm};
        sigemptyset(&alarm_action.sa_mask);
        sigset_t old_mask, alarm_set;
        struct sigaction old_action;
        struct itimerval timer = {.it_value = {.tv_usec = 100000}, .it_interval = {.tv_usec = 100000}};
        sigemptyset(&alarm_set);
        sigaddset(&alarm_set, SIGALRM);
        if (sigprocmask(SIG_UNBLOCK, &alarm_set, &old_mask) < 0) return stdout_failed(errno);
        if (sigaction(SIGALRM, &alarm_action, &old_action) < 0) return stdout_failed(errno);
        write_alarm = 0;
        if (setitimer(ITIMER_REAL, &timer, NULL) < 0) {
            int err = errno;
            (void)sigaction(SIGALRM, &old_action, NULL);
            (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
            return stdout_failed(err);
        }
        ssize_t n = write(STDOUT_FILENO, waiting_line + off, sizeof waiting_line - 1 - off);
        int write_errno = errno;
        struct itimerval stop_timer = {0};
        (void)setitimer(ITIMER_REAL, &stop_timer, NULL);
        (void)sigaction(SIGALRM, &old_action, NULL);
        (void)sigprocmask(SIG_SETMASK, &old_mask, NULL);
        if (n < 0 && write_errno == EINTR) {
            if (received) return 128 + received;
            if (write_alarm) {
                if (flock(gate, LOCK_SH | LOCK_NB) == 0) return 1;
                if (errno != EWOULDBLOCK) return stdout_failed(errno);
                continue;
            }
        }
        if (n < 0 && (write_errno == EAGAIN || write_errno == EWOULDBLOCK)) continue;
        if (n <= 0) return stdout_failed(n ? write_errno : EIO);
        off += (size_t)n;
    }
    return 0;
}

/* 0 once the shared lock is held; otherwise the exit status (gate closed). */
static int acquire_gate(int fd)
{
    bool waiting = false;
    for (;;) {
        if (received) { close(fd); return 128 + received; }
        if (flock(fd, LOCK_SH | LOCK_NB) == 0) return 0;
        int err = errno;
        if (err == EINTR) continue;
        if (err != EWOULDBLOCK) { close(fd); return unavailable(err, NULL, NULL); }
        if (!waiting) {
            waiting = true;
            /* Without stdout at startup print() is silent; write errors are fatal. */
            int status = stdout_open ? print_waiting(fd) : 0;
            if (status == 1) return 0;
            if (status) { close(fd); return status; }
        }
        /* The original retried every 50 ms; this blocks in flock until the update ends.  The
         * signal handler closes the descriptor, so a signal arriving between the check and
         * the call cannot leave flock blocked: it then fails with EBADF. */
        gate_waiting = fd;
        atomic_signal_fence(memory_order_seq_cst);
        int rc = received ? -1 : flock(fd, LOCK_SH);
        err = errno;
        atomic_signal_fence(memory_order_seq_cst);
        bool closed = gate_waiting < 0;
        gate_waiting = -1;
        atomic_signal_fence(memory_order_seq_cst);
        if (closed) return 128 + received;
        if (rc == 0) return 0;
        if (received) { close(fd); return 128 + received; }
        if (err != EINTR) { close(fd); return unavailable(err, NULL, NULL); }
    }
}

/* Popen(command, close_fds=True, start_new_session=True): PATH search like _posixsubprocess,
 * reporting the first exec error that is not ENOENT/ENOTDIR. */
static int spawn_game(char **argv, pid_t *pid)
{
    posix_spawnattr_t at;
    sigset_t defaults;
    char candidate[PATH_MAX];
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);   /* restore_signals=True */
    sigaddset(&defaults, SIGXFSZ);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGINT);
    posix_spawnattr_init(&at);
    posix_spawnattr_setsigdefault(&at, &defaults);
    posix_spawnattr_setsigmask(&at, &base_mask);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    const char *exe = argv[0];
    int err;
    if (strchr(exe, '/')) {
        err = posix_spawn(pid, exe, NULL, &at, argv, environ);
    } else {
        const char *path = getenv("PATH");
        int first = 0;
        if (!path) path = "/bin:/usr/bin";
        for (;;) {
            const char *colon = strchrnul(path, ':');
            size_t dir = (size_t)(colon - path);
            bool slash = dir && path[dir - 1] != '/';
            if (dir + slash + strlen(exe) >= sizeof candidate) err = ENAMETOOLONG;
            else {
                snprintf(candidate, sizeof candidate, "%.*s%s%s", (int)dir, path, slash ? "/" : "", exe);
                err = posix_spawn(pid, candidate, NULL, &at, argv, environ);
            }
            if (!err) break;
            if (err != ENOENT && err != ENOTDIR && !first) first = err;
            if (!*colon) { if (first) err = first; break; }
            path = colon + 1;
        }
    }
    posix_spawnattr_destroy(&at);
    return err;
}

/* Exited (zombie or already reaped) without consuming the status. */
static bool exited(pid_t pid, int pidfd)
{
    if (pidfd >= 0) {
        struct pollfd p = {.fd = pidfd, .events = POLLIN};
        return poll(&p, 1, 0) > 0 && (p.revents & POLLIN);
    }
    siginfo_t si;
    int rc;
    memset(&si, 0, sizeof si);
    do rc = waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT); while (rc < 0 && errno == EINTR);
    return rc < 0 ? errno == ECHILD : si.si_pid != 0;
}

/* One bit per Linux PID, cleared on reap and when escalation starts. */
static unsigned char sent[4194304 / 8];

static void signal_adopted(pid_t group, int sig)
{
    FILE *children = fopen("/proc/thread-self/children", "re");
    if (!children) return;
    int pid;
    while (fscanf(children, "%d", &pid) == 1) {
        if (pid <= 1 || (size_t)pid / 8 >= sizeof sent) continue;
        unsigned mask = 1u << (pid % 8);
        if (sent[pid / 8] & mask) continue;
        if ((group > 0 && getpgid(pid) == group) || kill(pid, sig) == 0)
            sent[pid / 8] |= mask;
    }
    fclose(children);
}

static double monotonic(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

#ifdef CLAW_GAME_SESSION_TEST
#define main claw_game_session_main
#endif
int main(int argc, char **argv)
{
    static const char usage[] = "Usage: claw-game-session -- command [arguments...]\n";
    if (argc < 3 || strcmp(argv[1], "--") != 0) {
        write_all(STDERR_FILENO, usage, sizeof usage - 1);
        return 2;
    }
    struct sigaction ignore = {.sa_handler = SIG_IGN}, handler = {.sa_handler = on_signal};
    stdout_open = fcntl(STDOUT_FILENO, F_GETFD) >= 0;
    sigaction(SIGPIPE, &ignore, NULL);   /* as the Python runtime does */
    sigaction(SIGXFSZ, &ignore, NULL);
    struct sigaction child = {.sa_handler = SIG_DFL};
    sigemptyset(&child.sa_mask);
    if (sigaction(SIGCHLD, &child, NULL) < 0) return unavailable(errno, NULL, NULL);
    sigprocmask(SIG_SETMASK, NULL, &base_mask);
    cancel_mask = base_mask;
    sigaddset(&cancel_mask, SIGTERM);
    sigaddset(&cancel_mask, SIGINT);
    sigemptyset(&handler.sa_mask);
    sigaction(SIGTERM, &handler, NULL);
    sigaction(SIGINT, &handler, NULL);
    close_from(3);

    const char *gate = getenv("CLAW_GAMEPLAY_GATE");
    if (!gate || !*gate) gate = GATE;
    int fd;
    do fd = open(gate, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW); while (fd < 0 && errno == EINTR);
    if (fd < 0) return unavailable(errno, gate, NULL);
    struct stat st;
    if (fstat(fd, &st) < 0) { int err = errno; close(fd); return unavailable(err, NULL, NULL); }
    if (S_ISDIR(st.st_mode)) {   /* os.fdopen() refuses a directory, naming the descriptor */
        char text[96];
        snprintf(text, sizeof text, "[Errno %d] %s: %d", EISDIR, strerror(EISDIR), fd);
        close(fd);
        return unavailable(0, NULL, text);
    }
    if (!S_ISREG(st.st_mode)) { close(fd); return unavailable(0, NULL, "gameplay gate must be a regular file"); }
    int status = acquire_gate(fd);
    if (status) return status;
    if (received) { close(fd); return 128 + received; }

    pid_t pid;
    int err;
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) < 0) {
        err = errno;
        close(fd);
        return unavailable(err, NULL, NULL);
    }
    err = spawn_game(argv + 2, &pid);
    if (err) { close(fd); return unavailable(err, argv[2], NULL); }
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    bool forwarded = false, killed = false;
    double deadline = 0;
    for (;;) {
        if (received && !forwarded) {
            (void)killpg(pid, received);
            forwarded = true;
            deadline = monotonic() + 3.0;
        }
        bool leader_done = exited(pid, pidfd);
        if (leader_done && (!forwarded || killed || !group_has_workers(pid))) break;
        if (forwarded && !killed && monotonic() >= deadline) {
            killpg(pid, SIGKILL);
            memset(sent, 0, sizeof sent);
            killed = true;
        }
        if (forwarded) signal_adopted(pid, killed ? SIGKILL : received);
        /* Wait for the leader to exit or the first TERM/INT; the signals are unblocked only
         * inside ppoll, so neither can be missed.  Without a pidfd keep the 50 ms cadence. */
        struct pollfd p = {.fd = leader_done ? -1 : pidfd, .events = POLLIN};
        struct timespec tick = {0, 50000000L};
        sigprocmask(SIG_SETMASK, &cancel_mask, NULL);
        if (!received || forwarded)
            (void)ppoll(&p, 1, p.fd < 0 || (forwarded && !killed) ? &tick : NULL, &base_mask);
        sigprocmask(SIG_SETMASK, &base_mask, NULL);
    }
    int group_sig = killed ? SIGKILL : forwarded ? received : 0;
    int rc;
    do rc = waitpid(pid, &status, 0); while (rc < 0 && errno == EINTR);
    if (pidfd >= 0) close(pidfd);
    /* A child may have started a new session. Keep the gate until every
     * generation has exited, including children adopted during cancellation. */
    for (;;) {
        if (received) {
            if (!forwarded) {
                forwarded = true;
                deadline = monotonic() + 3.0;
            }
            if (!killed && monotonic() >= deadline) {
                memset(sent, 0, sizeof sent);
                killed = true;
            }
            int sig = killed ? SIGKILL : received;
            signal_adopted(group_sig == sig ? pid : -1, sig);
        }
        /* Peek first so a TERM just before waitpid cannot strand us there. */
        siginfo_t info = {0};
        int ready = waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT);
        if (ready < 0 && errno != ECHILD) continue;
        if (ready == 0 && !info.si_pid) {
            struct timespec tick = {0, 50000000L};
            nanosleep(&tick, NULL);
            continue;
        }
        pid_t reaped = waitpid(-1, NULL, 0);
        if (reaped < 0 && errno == ECHILD) break;
        if (reaped > 0 && (size_t)reaped / 8 < sizeof sent)
            sent[reaped / 8] &= ~(1u << (reaped % 8));
    }
    close(fd);
    if (received) return 128 + received;
    if (rc < 0) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
