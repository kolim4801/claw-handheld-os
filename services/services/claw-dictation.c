/* claw-dictation: on-demand local keyboard dictation. No recording or model
 * remains idle.
 *
 *   claw-dictation [toggle|cancel]   (the keyboard's Mic key sends F22; labwc runs "toggle")
 *   claw-dictation worker            (internal: started detached by toggle)
 *
 * The first tap starts a worker that records the microphone with pw-record
 * (max 45 s), the next tap finishes the recording (a tap while recognising
 * cancels). whisper-cli (Vulkan build, CPU build as fallback) transcribes
 * locally, and wtype types the text only while the original text field still
 * has the focus (wlrctl); otherwise the text waits for an explicit Mic
 * confirmation. Progress is shown with notify-send. State lives in
 * $XDG_RUNTIME_DIR/claw-dictation.json, the last transcript in
 * ~/.cache/claw-speech/latest-transcript.txt.
 *
 * C port of the Python tool with the same CLI, state file format, messages,
 * timeouts, signals and exit codes. CLAW_DICTATION_ROOT prefixes /home/claw
 * and the whisper-cli paths (tests only; ignored for AT_SECURE execution).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/close_range.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LIMIT 45
#define MIC "alsa_input.pci-0000_00_1f.3-platform-skl_hda_dsp_generic.HiFi__Mic1__source"
#define GPU "/opt/claw-whisper-candidate-20261001/build-vulkan/bin/whisper-cli"
#define CPU "/opt/claw-whisper-candidate-20261001/build/bin/whisper-cli"
#define CLEAN_CAP (4096 * 4 + 1)

extern char **environ;

enum { OK, ERR, FATAL };   /* ERR: what the worker's except clause catches; FATAL: escapes it */
#define TRY(call) do { int rc_ = (call); if (rc_) return rc_; } while (0)

static char runtime[PATH_MAX], state_path[PATH_MAX], state_new[PATH_MAX], home[PATH_MAX];
static char model[PATH_MAX], vad[PATH_MAX], gpu_cli[PATH_MAX], cpu_cli[PATH_MAX], self_path[PATH_MAX];
static char out_buf[1 << 20];
static size_t out_len;
static char first_focus[1 << 20], current_focus[1 << 20], text_buf[CLEAN_CAP], escaped[CLEAN_CAP * 6];
static size_t first_len, current_len;
static volatile sig_atomic_t finish_flag, cancel_flag;

/* ---------------------------------------------------------------- utilities */

static double monotonic(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* time.sleep(): resumes after signal handlers (PEP 475). */
static void pause_seconds(double seconds)
{
    struct timespec ts = {(time_t)seconds, (long)((seconds - (time_t)seconds) * 1e9)};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static int join(char *out, const char *a, const char *b)
{
    return (size_t)snprintf(out, PATH_MAX, "%s%s", a, b) < PATH_MAX ? OK : ERR;
}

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

/* int(text): surrounding whitespace, sign, single underscores between digits. */
static int py_int(const char *s, size_t n, long long *out)
{
    size_t start = 0, len = n, i;
    long long value = 0;
    int negative = 0, digits = 0;
    py_strip(s, &start, &len);
    s += start;
    i = 0;
    if (i < len && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
    for (; i < len; i++) {
        if (s[i] == '_' && digits && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9') continue;
        if (s[i] < '0' || s[i] > '9' || value > (INT64_MAX - 9) / 10) return 0;
        value = value * 10 + (s[i] - '0');
        digits++;
    }
    if (!digits) return 0;
    *out = negative ? -value : value;
    return 1;
}

static ssize_t read_path(const char *path, char *buf, size_t cap)
{
    size_t len = 0;
    int fd;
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

static int write_all(int fd, const char *data, size_t len)
{
    while (len) {
        ssize_t put = write(fd, data, len);
        if (put < 0 && errno == EINTR) continue;
        if (put < 0) return -1;
        data += put;
        len -= (size_t)put;
    }
    return 0;
}

/* Path.write_text() + chmod(0o600) + os.replace(). */
static int replace_file(const char *tmp, const char *final, const char *data, size_t len)
{
    int fd;
    do fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666); while (fd < 0 && errno == EINTR);
    if (fd < 0) return ERR;
    const int failed = write_all(fd, data, len) < 0;
    if ((close(fd) < 0 && errno != EINTR) || failed) return ERR;
    return chmod(tmp, 0600) < 0 || rename(tmp, final) < 0 ? ERR : OK;
}

/* ------------------------------------------------------------ child processes */

struct child { pid_t pid; int pidfd, done, status; };
#define INHERIT (-1)
#define DEVNULL (-2)

static int spawn(struct child *c, char *const argv[], int search, int in, int out, int err, int session)
{
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    sigset_t defaults;
    const int fds[3] = {in, out, err};
    short flags = POSIX_SPAWN_SETSIGDEF;
    pid_t pid;

    posix_spawn_file_actions_init(&actions);
    for (int slot = 0; slot < 3; slot++) {
        if (fds[slot] == DEVNULL) posix_spawn_file_actions_addopen(&actions, slot, "/dev/null", O_RDWR, 0);
        else if (fds[slot] >= 0) posix_spawn_file_actions_adddup2(&actions, fds[slot], slot);
    }
    /* Python ignores SIGPIPE/SIGXFSZ itself but restores them for children. */
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    sigaddset(&defaults, SIGXFSZ);
    posix_spawnattr_init(&attr);
    posix_spawnattr_setsigdefault(&attr, &defaults);
    if (session) flags |= POSIX_SPAWN_SETSID;            /* start_new_session=True */
    posix_spawnattr_setflags(&attr, flags);
    const int rc = search ? posix_spawnp(&pid, argv[0], &actions, &attr, argv, environ)
                          : posix_spawn(&pid, argv[0], &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (rc) { errno = rc; return ERR; }
    c->pid = pid;
    c->pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    c->done = 0;
    c->status = 0;
    return OK;
}

/* Popen.poll(): 1 once the child has exited (and is reaped). */
static int child_poll(struct child *c)
{
    if (c->done) return 1;
    pid_t got = waitpid(c->pid, &c->status, WNOHANG);
    if (got == c->pid || (got < 0 && errno == ECHILD)) {
        c->done = 1;
        if (c->pidfd >= 0) close(c->pidfd);
        c->pidfd = -1;
    }
    return c->done;
}

/* Popen.wait(timeout): 1 if the child exited in time. */
static int child_wait(struct child *c, double seconds)
{
    const double deadline = monotonic() + seconds;
    while (!child_poll(c)) {
        const double left = deadline - monotonic();
        if (left <= 0) return 0;
        if (c->pidfd >= 0) {
            struct pollfd pfd = {c->pidfd, POLLIN, 0};
            poll(&pfd, 1, (int)(left * 1000) + 1);
        } else {
            pause_seconds(left < 0.005 ? left : 0.005);
        }
    }
    return 1;
}

static int exit_code(const struct child *c)
{
    return WIFEXITED(c->status) ? WEXITSTATUS(c->status) : -WTERMSIG(c->status);
}

/* stop_child(): signal a running child, then SIGKILL after 0.25 s. */
static int stop_child(struct child *c, int interrupt)
{
    if (!c->pid) return OK;
    if (!child_poll(c)) kill(c->pid, interrupt ? SIGINT : SIGTERM);
    if (!child_wait(c, 0.25)) {
        if (!child_poll(c)) kill(c->pid, SIGKILL);
        if (!child_wait(c, 1)) return ERR;
    }
    c->pid = 0;
    return OK;
}

enum { RUN_OK, RUN_FAILED };

/* subprocess.run(argv, capture_output=True, text=True, timeout=...). Spawn
 * failures, timeouts and undecodable output are all ERR for the callers;
 * captured stdout lands in out_buf with text-mode newlines. */
static int run_capture(char *const argv[], int timeout_ms, int *code)
{
    int out_pipe[2], err_pipe[2];
    struct utf8 out_v = {0, 0x80, 0xBF, 0}, err_v = {0, 0x80, 0xBF, 0};
    struct child c;
    out_len = 0;
    if (pipe2(out_pipe, O_CLOEXEC) < 0) return ERR;
    if (pipe2(err_pipe, O_CLOEXEC) < 0) { close(out_pipe[0]); close(out_pipe[1]); return ERR; }
    const int spawned = spawn(&c, argv, 1, INHERIT, out_pipe[1], err_pipe[1], 0);
    close(out_pipe[1]);
    close(err_pipe[1]);
    if (spawned != OK) { close(out_pipe[0]); close(err_pipe[0]); return ERR; }
    const double deadline = monotonic() + timeout_ms / 1000.0;
    int open_out = 1, open_err = 1, timed_out = 0;
    while (open_out || open_err || !child_poll(&c)) {
        struct pollfd fds[3];
        int n = 0, out_i = -1, err_i = -1;
        const double left = deadline - monotonic();
        if (left <= 0) { timed_out = 1; break; }
        if (open_out) { out_i = n; fds[n++] = (struct pollfd){out_pipe[0], POLLIN, 0}; }
        if (open_err) { err_i = n; fds[n++] = (struct pollfd){err_pipe[0], POLLIN, 0}; }
        int wait_ms = (int)(left * 1000) + 1;
        if (!open_out && !open_err) {
            if (c.pidfd >= 0) fds[n++] = (struct pollfd){c.pidfd, POLLIN, 0};
            else if (wait_ms > 5) wait_ms = 5;
        }
        if (poll(fds, (nfds_t)n, wait_ms) < 0 && errno != EINTR) { timed_out = 1; break; }
        for (int k = 0; k < 2; k++) {
            const int idx = k ? err_i : out_i;
            if (idx < 0 || !fds[idx].revents) continue;
            char chunk[65536];
            ssize_t got = read(k ? err_pipe[0] : out_pipe[0], chunk, sizeof chunk);
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) {
                if (k) open_err = 0; else open_out = 0;
                continue;
            }
            utf8_feed(k ? &err_v : &out_v, (unsigned char *)chunk, (size_t)got);
            if (!k) {
                const size_t keep = (size_t)got < sizeof out_buf - out_len ? (size_t)got : sizeof out_buf - out_len;
                memcpy(out_buf + out_len, chunk, keep);
                out_len += keep;
            }
        }
    }
    close(out_pipe[0]);
    close(err_pipe[0]);
    if (timed_out) {
        if (!child_poll(&c)) {
            kill(c.pid, SIGKILL);
            while (waitpid(c.pid, &c.status, 0) < 0 && errno == EINTR) {}
        }
        if (c.pidfd >= 0) close(c.pidfd);
        return ERR;
    }
    if (!utf8_ok(&out_v) || !utf8_ok(&err_v)) return ERR;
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
    *code = exit_code(&c);
    return OK;
}

/* ------------------------------------------------------------------ text */

static int is_space_cp(uint32_t c)
{
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* clean_text(): ' '.join(text.split()); whisper's silence markers become '';
 * control characters (incl. newline/Return) never reach a terminal; at most
 * 4096 characters. Streaming, strict UTF-8 (undecodable input is ERR). */
struct cleaner {
    unsigned char seq[4];
    unsigned need, have, bad;
    unsigned char lo, hi;
    int in_token, pending_space;
    size_t value_cps, out_cps, out_len;
    uint32_t head[14];
    char *out;
};

static void clean_emit(struct cleaner *k, uint32_t cp, const unsigned char *bytes, size_t len)
{
    if (k->value_cps < 14) k->head[k->value_cps] = cp;
    k->value_cps++;
    if (cp >= 32 && cp != 127 && k->out_cps < 4096) {
        memcpy(k->out + k->out_len, bytes, len);
        k->out_len += len;
        k->out_cps++;
    }
}

static void clean_cp(struct cleaner *k, uint32_t cp, const unsigned char *bytes, size_t len)
{
    if (is_space_cp(cp)) {
        if (k->in_token) k->in_token = 0, k->pending_space = 1;
        return;
    }
    if (k->pending_space) {
        clean_emit(k, ' ', (const unsigned char *)" ", 1);
        k->pending_space = 0;
    }
    clean_emit(k, cp, bytes, len);
    k->in_token = 1;
}

static void clean_feed(struct cleaner *k, const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n && !k->bad; i++) {
        const unsigned char c = s[i];
        if (k->need) {
            if (c < k->lo || c > k->hi) { k->bad = 1; break; }
            k->lo = 0x80, k->hi = 0xBF;
            k->seq[k->have++] = c;
            if (--k->need) continue;
            uint32_t cp = k->seq[0] & (k->have == 2 ? 0x1F : k->have == 3 ? 0x0F : 0x07);
            for (unsigned j = 1; j < k->have; j++) cp = cp << 6 | (k->seq[j] & 0x3F);
            clean_cp(k, cp, k->seq, k->have);
            continue;
        }
        if (c < 0x80) { clean_cp(k, c, &s[i], 1); continue; }
        k->lo = 0x80, k->hi = 0xBF, k->have = 1, k->seq[0] = c;
        if (c >= 0xC2 && c <= 0xDF) k->need = 1;
        else if (c >= 0xE0 && c <= 0xEF) { k->need = 2; if (c == 0xE0) k->lo = 0xA0; if (c == 0xED) k->hi = 0x9F; }
        else if (c >= 0xF0 && c <= 0xF4) { k->need = 3; if (c == 0xF0) k->lo = 0x90; if (c == 0xF4) k->hi = 0x8F; }
        else k->bad = 1;
    }
}

/* re.fullmatch(r'(?:\[(?:blank_audio|music|silence)\]|\(silence\))', value, re.I),
 * including Python's Unicode case folds (ſ, K, İ, ı). */
static int silence_marker(const struct cleaner *k)
{
    static const char *const MARKERS[] = {"[blank_audio]", "[music]", "[silence]", "(silence)"};
    for (size_t m = 0; m < 4; m++) {
        const char *p = MARKERS[m];
        if (strlen(p) != k->value_cps) continue;
        size_t i = 0;
        for (; p[i]; i++) {
            const uint32_t c = k->head[i], want = (unsigned char)p[i];
            if (c == want) continue;
            if (want >= 'a' && want <= 'z' &&
                (c == want - 32 || (want == 's' && c == 0x17F) || (want == 'k' && c == 0x212A) ||
                 (want == 'i' && (c == 0x130 || c == 0x131))))
                continue;
            break;
        }
        if (!p[i]) return 1;
    }
    return 0;
}

static int clean_finish(struct cleaner *k, size_t *len)
{
    if (k->bad || k->need) return ERR;
    if (silence_marker(k)) k->out_len = 0;
    k->out[k->out_len] = '\0';
    *len = k->out_len;
    return OK;
}

static int clean_text(const char *text, size_t n, char *out, size_t *len)
{
    struct cleaner k = {.out = out};
    clean_feed(&k, (const unsigned char *)text, n);
    return clean_finish(&k, len);
}

static int clean_file(const char *path, char *out, size_t *len)
{
    struct cleaner k = {.out = out};
    char chunk[65536];
    int fd;
    do fd = open(path, O_RDONLY | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0) return ERR;
    for (;;) {
        ssize_t got = read(fd, chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { close(fd); return ERR; }
        if (!got) break;
        clean_feed(&k, (unsigned char *)chunk, (size_t)got);
    }
    close(fd);
    return clean_finish(&k, len);
}

static const char *html_escape(const char *s)
{
    char *o = escaped;
    for (; *s; s++) {
        const char *r = *s == '&' ? "&amp;" : *s == '<' ? "&lt;" : *s == '>' ? "&gt;"
                      : *s == '"' ? "&quot;" : *s == '\'' ? "&#x27;" : NULL;
        if (r) o = stpcpy(o, r); else *o++ = *s;
    }
    *o = '\0';
    return escaped;
}

/* json.dumps(str, ensure_ascii=False) */
static char *json_string(char *o, const char *s, size_t n)
{
    *o++ = '"';
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)s[i];
        const char *r = c == '"' ? "\\\"" : c == '\\' ? "\\\\" : c == '\n' ? "\\n" : c == '\r' ? "\\r"
                      : c == '\t' ? "\\t" : c == '\b' ? "\\b" : c == '\f' ? "\\f" : NULL;
        if (r) o = stpcpy(o, r);
        else if (c < 0x20) o += sprintf(o, "\\u%04x", c);
        else *o++ = (char)c;
    }
    *o++ = '"';
    return o;
}

/* ------------------------------------------------------------------ state */

struct state { int has_pid, pid_ok, pid_number, has_tick, has_phase; long long pid; char tick[64], phase[32]; };

struct json { const char *s; size_t n, i; };

static void json_ws(struct json *j)
{
    while (j->i < j->n && (j->s[j->i] == ' ' || j->s[j->i] == '\t' || j->s[j->i] == '\n' || j->s[j->i] == '\r')) j->i++;
}

static int hex4(const char *s, unsigned *v)
{
    *v = 0;
    for (int i = 0; i < 4; i++) {
        const char c = s[i];
        unsigned d = c >= '0' && c <= '9' ? (unsigned)(c - '0') : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (unsigned)((c | 0x20) - 'a' + 10) : 16;
        if (d > 15) return 0;
        *v = *v << 4 | d;
    }
    return 1;
}

/* Decodes a JSON string into out (truncated to cap-1 bytes; *len is the full length). */
static int json_str(struct json *j, char *out, size_t cap, size_t *len)
{
    size_t n = 0;
    if (j->i >= j->n || j->s[j->i] != '"') return 0;
    for (j->i++; j->i < j->n; j->i++) {
        unsigned char c = (unsigned char)j->s[j->i];
        char enc[4];
        size_t el = 1;
        if (c == '"') {
            j->i++;
            if (out && cap) out[n < cap ? n : cap - 1] = '\0';
            *len = n;
            return 1;
        }
        if (c < 0x20) return 0;                          /* strict: no raw control characters */
        enc[0] = (char)c;
        if (c == '\\') {
            if (++j->i >= j->n) return 0;
            c = (unsigned char)j->s[j->i];
            const char *simple = strchr("\"\\/bfnrt", c);
            if (c && simple) {
                enc[0] = "\"\\/\b\f\n\r\t"[simple - "\"\\/bfnrt"];
            } else if (c == 'u') {
                unsigned cp, lo;
                if (j->i + 4 >= j->n || !hex4(j->s + j->i + 1, &cp)) return 0;
                j->i += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && j->i + 6 < j->n && j->s[j->i + 1] == '\\' &&
                    j->s[j->i + 2] == 'u' && hex4(j->s + j->i + 3, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    j->i += 6;
                }
                if (cp < 0x80) enc[0] = (char)cp;
                else if (cp < 0x800) enc[0] = (char)(0xC0 | cp >> 6), enc[1] = (char)(0x80 | (cp & 0x3F)), el = 2;
                else if (cp < 0x10000) enc[0] = (char)(0xE0 | cp >> 12), enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F)),
                                       enc[2] = (char)(0x80 | (cp & 0x3F)), el = 3;
                else enc[0] = (char)(0xF0 | cp >> 18), enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F)),
                     enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F)), enc[3] = (char)(0x80 | (cp & 0x3F)), el = 4;
            } else {
                return 0;
            }
        }
        for (size_t k = 0; k < el; k++, n++)
            if (out && n + 1 < cap) out[n] = enc[k];
    }
    return 0;
}

enum { J_OTHER, J_STR, J_INT, J_FLOAT, J_BOOL };
struct jval { int type; long long i; double f; char str[64]; size_t len; };

static int json_value(struct json *j, int depth, struct jval *v)
{
    static const char *const WORDS[] = {"true", "false", "null", "NaN", "Infinity", "-Infinity"};
    json_ws(j);
    if (j->i >= j->n || depth > 512) return 0;
    const char c = j->s[j->i];
    if (v) v->type = J_OTHER;
    if (c == '"') {
        char tmp[64];
        size_t len;
        if (!json_str(j, v ? v->str : tmp, 64, &len)) return 0;
        if (v) v->type = J_STR, v->len = len;
        return 1;
    }
    if (c == '{' || c == '[') {
        const char close = c == '{' ? '}' : ']';
        j->i++;
        json_ws(j);
        if (j->i < j->n && j->s[j->i] == close) { j->i++; return 1; }
        for (;;) {
            if (c == '{') {
                size_t len;
                json_ws(j);
                if (!json_str(j, NULL, 0, &len)) return 0;
                json_ws(j);
                if (j->i >= j->n || j->s[j->i++] != ':') return 0;
            }
            if (!json_value(j, depth + 1, NULL)) return 0;
            json_ws(j);
            if (j->i >= j->n) return 0;
            if (j->s[j->i] == close) { j->i++; return 1; }
            if (j->s[j->i++] != ',') return 0;
        }
    }
    for (size_t w = 0; w < 6; w++) {
        const size_t len = strlen(WORDS[w]);
        if (j->n - j->i >= len && !memcmp(j->s + j->i, WORDS[w], len)) {
            j->i += len;
            if (v && w < 2) v->type = J_BOOL, v->i = w == 0;
            if (v && w >= 3) v->type = J_FLOAT, v->f = w == 3 ? NAN : w == 4 ? INFINITY : -INFINITY;
            return 1;
        }
    }
    const size_t start = j->i;                           /* -?(0|[1-9]d*)(.d+)?([eE][+-]?d+)? */
    int is_float = 0;
    if (j->i < j->n && j->s[j->i] == '-') j->i++;
    if (j->i < j->n && j->s[j->i] == '0') j->i++;
    else if (j->i < j->n && j->s[j->i] >= '1' && j->s[j->i] <= '9')
        while (j->i < j->n && j->s[j->i] >= '0' && j->s[j->i] <= '9') j->i++;
    else return 0;
    if (j->i + 1 < j->n && j->s[j->i] == '.' && j->s[j->i + 1] >= '0' && j->s[j->i + 1] <= '9') {
        is_float = 1;
        for (j->i++; j->i < j->n && j->s[j->i] >= '0' && j->s[j->i] <= '9'; j->i++) {}
    }
    if (j->i < j->n && (j->s[j->i] == 'e' || j->s[j->i] == 'E')) {
        size_t e = j->i + 1;
        if (e < j->n && (j->s[e] == '+' || j->s[e] == '-')) e++;
        if (e < j->n && j->s[e] >= '0' && j->s[e] <= '9') {
            is_float = 1;
            for (j->i = e; j->i < j->n && j->s[j->i] >= '0' && j->s[j->i] <= '9'; j->i++) {}
        }
    }
    if (v) {
        char num[64];
        const size_t len = j->i - start < sizeof num - 1 ? j->i - start : sizeof num - 1;
        memcpy(num, j->s + start, len);
        num[len] = '\0';
        if (is_float) v->type = J_FLOAT, v->f = strtod(num, NULL);
        else if (py_int(num, len, &v->i)) v->type = J_INT;
    }
    return 1;
}

/* read_state(): json.loads of the state file, {} when unreadable or invalid. */
static void read_state(struct state *st)
{
    static char buf[sizeof first_focus * 6 + 256];
    memset(st, 0, sizeof *st);
    ssize_t n = read_path(state_path, buf, sizeof buf);
    if (n < 0 || !utf8_valid(buf, (size_t)n)) return;
    struct json j = {buf, (size_t)n, 0};
    struct state found = {0};
    json_ws(&j);
    if (j.i >= j.n || buf[j.i] != '{') return;           /* non-object JSON: treated as {} */
    j.i++;
    json_ws(&j);
    if (j.i < j.n && buf[j.i] == '}') {
        j.i++;
    } else {
        for (;;) {
            char key[16];
            size_t key_len;
            struct jval v;
            json_ws(&j);
            if (!json_str(&j, key, sizeof key, &key_len)) return;
            json_ws(&j);
            if (j.i >= j.n || buf[j.i++] != ':' || !json_value(&j, 1, &v)) return;
            if (key_len == 3 && !strcmp(key, "pid")) {
                found.has_pid = 1;
                found.pid_ok = 1;
                found.pid_number = v.type != J_STR;
                if (v.type == J_INT || v.type == J_BOOL) found.pid = v.i;
                else if (v.type == J_FLOAT && v.f == v.f && v.f > -9e18 && v.f < 9e18) found.pid = (long long)v.f;
                else if (!(v.type == J_STR && py_int(v.str, v.len, &found.pid))) found.pid_ok = 0;
            } else if (key_len == 9 && !strcmp(key, "starttick")) {
                found.has_tick = 1;
                if (v.type == J_STR && v.len < sizeof found.tick) memcpy(found.tick, v.str, v.len + 1);
                else if (v.type == J_INT) snprintf(found.tick, sizeof found.tick, "%lld", v.i);
                else snprintf(found.tick, sizeof found.tick, "<%d>", v.type);  /* str() never a tick */
            } else if (key_len == 5 && !strcmp(key, "phase")) {
                found.has_phase = 1;
                found.phase[0] = '\0';
                if (v.type == J_STR && v.len < sizeof found.phase) memcpy(found.phase, v.str, v.len + 1);
            }
            json_ws(&j);
            if (j.i >= j.n) return;
            if (buf[j.i] == '}') { j.i++; break; }
            if (buf[j.i++] != ',') return;
        }
    }
    json_ws(&j);
    if (j.i == j.n) *st = found;
}

/* /proc/PID/stat rsplit(')', 1)[1].split()[19] */
static int starttick(long long pid, char *out, size_t cap)
{
    char path[64], buf[4096];
    snprintf(path, sizeof path, "/proc/%lld/stat", pid);
    ssize_t n = read_path(path, buf, sizeof buf);
    if (n < 0 || !utf8_valid(buf, (size_t)n)) return ERR;
    const char *close_paren = memrchr(buf, ')', (size_t)n);
    if (!close_paren) return ERR;
    size_t pos = (size_t)(close_paren + 1 - buf), start = 0, len = 0;
    for (int i = 0; i < 20; i++)
        if (!next_token(buf, (size_t)n, &pos, &start, &len)) return ERR;
    if (len >= cap) return ERR;
    memcpy(out, buf + start, len);
    out[len] = '\0';
    return OK;
}

static int is_worker(const struct state *st)
{
    char tick[64], path[64];
    static char cmd[1 << 16];
    static char status[16384];
    if (!st->has_pid || !st->pid_ok || st->pid <= 1 || st->pid > INT_MAX) return 0;
    if (starttick(st->pid, tick, sizeof tick) != OK || !st->has_tick || strcmp(tick, st->tick)) return 0;
    snprintf(path, sizeof path, "/proc/%lld/cmdline", st->pid);
    ssize_t n = read_path(path, cmd, sizeof cmd);
    if (n < 0) return 0;
    int has_path = 0, has_worker = 0;
    for (ssize_t i = 0; i <= n;) {                       /* split(b'\0') keeps empty parts */
        ssize_t j = i;
        while (j < n && cmd[j]) j++;
        const size_t len = (size_t)(j - i);
        has_path |= len == strlen(self_path) && !memcmp(cmd + i, self_path, len);
        has_worker |= len == 6 && !memcmp(cmd + i, "worker", 6);
        i = j + 1;
    }
    snprintf(path, sizeof path, "/proc/%lld/status", st->pid);
    n = read_path(path, status, sizeof status);
    if (n < 0 || !utf8_valid(status, (size_t)n)) return 0;
    size_t pos = 0, start, len;
    while (next_line(status, (size_t)n, &pos, &start, &len)) {
        if (len < 4 || memcmp(status + start, "Uid:", 4)) continue;
        size_t tpos = start, ts, tl;
        long long uid;
        if (!next_token(status, start + len, &tpos, &ts, &tl) || !next_token(status, start + len, &tpos, &ts, &tl) ||
            !py_int(status + ts, tl, &uid))
            return 0;
        return has_path && has_worker && uid == (long long)getuid();
    }
    return 0;
}

static int save_state(const char *phase, const char *key, const char *value, size_t value_len)
{
    static char json[sizeof first_focus * 6 + 256];
    char tick[64];
    TRY(starttick(getpid(), tick, sizeof tick));
    char *o = json + sprintf(json, "{\"pid\": %d, \"starttick\": \"%s\", \"phase\": \"%s\"", (int)getpid(), tick, phase);
    if (key) {
        o += sprintf(o, ", \"%s\": ", key);
        o = json_string(o, value, value_len);
    }
    *o++ = '}';
    return replace_file(state_new, state_path, json, (size_t)(o - json));
}

/* ----------------------------------------------------------------- worker */

static long long notice_id;

static int notice_show(const char *title, const char *body)
{
    char id[32];
    char *argv[12];
    int n = 0, code = 0;
    argv[n++] = (char *)"notify-send";
    argv[n++] = (char *)"--app-name=DICTATION";
    argv[n++] = (char *)"--print-id";
    argv[n++] = (char *)"--expire-time=10000";
    if (notice_id) {
        snprintf(id, sizeof id, "%lld", notice_id);
        argv[n++] = (char *)"--replace-id";
        argv[n++] = id;
    }
    argv[n++] = (char *)title;
    argv[n++] = (char *)html_escape(body);
    argv[n] = NULL;
    TRY(run_capture(argv, 2000, &code));
    long long value;
    if (code == 0 && py_int(out_buf, out_len, &value)) notice_id = value;
    return OK;
}

static int notice_close(void)
{
    char id[32];
    int code;
    if (!notice_id) return OK;
    snprintf(id, sizeof id, "%lld", notice_id);
    char *argv[] = {(char *)"gdbus", (char *)"call", (char *)"--session", (char *)"--dest",
                    (char *)"org.freedesktop.Notifications", (char *)"--object-path",
                    (char *)"/org/freedesktop/Notifications", (char *)"--method",
                    (char *)"org.freedesktop.Notifications.CloseNotification", id, NULL};
    return run_capture(argv, 2000, &code);
}

static int is_launcher(const char *focus_text, size_t len)
{
    return len >= 14 && !strncasecmp(focus_text, "claw-launcher:", 14);
}

static int same_focus(const char *a, size_t an, const char *b, size_t bn)
{
    return an && an == bn && !memcmp(a, b, an) && !is_launcher(a, an);
}

/* The active toplevel ("app_id: title"), or "" when it is not unique. */
static int focus(char *out, size_t *len)
{
    char *active_argv[] = {(char *)"wlrctl", (char *)"toplevel", (char *)"list", (char *)"state:active", NULL};
    char *all_argv[] = {(char *)"wlrctl", (char *)"toplevel", (char *)"list", NULL};
    int code = 0;
    size_t start = 0, n, pos = 0, ls, ll, count = 0;
    *len = 0;
    TRY(run_capture(active_argv, 2000, &code));
    if (code) return ERR;                                /* check=True */
    n = out_len;
    py_strip(out_buf, &start, &n);
    if (!n) return OK;
    memcpy(out, out_buf + start, n);
    TRY(run_capture(all_argv, 2000, &code));
    if (code) return ERR;
    while (next_line(out_buf, out_len, &pos, &ls, &ll))
        count += ll == n && !memcmp(out_buf + ls, out, n);
    if (count == 1) *len = n;
    return OK;
}

static int deliver(const char *raw, const char *target, size_t target_len, int *delivered)
{
    static char text[CLEAN_CAP];
    size_t len;
    int pipefd[2], rc = OK;
    struct child c = {0};
    *delivered = 0;
    TRY(clean_text(raw, strlen(raw), text, &len));
    if (!len || cancel_flag) return OK;
    TRY(focus(current_focus, &current_len));
    if (!same_focus(target, target_len, current_focus, current_len) || cancel_flag) return OK;
    if (pipe2(pipefd, O_CLOEXEC) < 0) return ERR;
    char *argv[] = {(char *)"wtype", (char *)"-", NULL};
    if (spawn(&c, argv, 1, pipefd[0], DEVNULL, DEVNULL, 0) != OK) {
        close(pipefd[0]);
        close(pipefd[1]);
        return ERR;
    }
    close(pipefd[0]);
    fcntl(pipefd[1], F_SETFL, O_NONBLOCK);
    int stdin_open = 1;
    size_t written = 0;
    const double deadline = monotonic() + 15;
    while (!cancel_flag && monotonic() < deadline) {
        if ((rc = focus(current_focus, &current_len))) break;
        if (!same_focus(target, target_len, current_focus, current_len) || cancel_flag) break;
        const double until = monotonic() + 0.02;         /* communicate(timeout=.02) */
        while (stdin_open) {
            ssize_t put = write(pipefd[1], text + written, len - written);
            if (put > 0) written += (size_t)put;
            if (written == len || (put < 0 && errno == EPIPE)) {
                close(pipefd[1]);
                stdin_open = 0;
                break;
            }
            if (put < 0 && errno != EAGAIN && errno != EINTR) { rc = ERR; break; }
            const double left = until - monotonic();
            if (left <= 0) break;
            struct pollfd pfd = {pipefd[1], POLLOUT, 0};
            poll(&pfd, 1, (int)(left * 1000) + 1);
        }
        if (rc) break;
        if (!stdin_open && child_wait(&c, until - monotonic())) {
            *delivered = exit_code(&c) == 0 && !cancel_flag;
            break;
        }
    }
    if (stdin_open) close(pipefd[1]);
    const int stopped = stop_child(&c, 0);
    return rc ? rc : stopped;
}

/* Path.mkdir(mode, parents=True, exist_ok=True); parents get 0o777. */
static int make_dirs(char *path, mode_t mode)
{
    struct stat st;
    if (mkdir(path, mode) == 0) return OK;
    if (errno == ENOENT) {
        char *slash = strrchr(path, '/');
        if (!slash || slash == path) return ERR;
        *slash = '\0';
        const int rc = make_dirs(path, 0777);
        *slash = '/';
        if (rc) return rc;
        if (mkdir(path, mode) == 0) return OK;
        if (errno == ENOENT) return ERR;
    }
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode) ? OK : ERR;
}

static int retain_text(const char *text, size_t len)
{
    char dir[PATH_MAX], tmp[PATH_MAX], final[PATH_MAX];
    TRY(join(dir, home, "/.cache/claw-speech"));
    TRY(make_dirs(dir, 0700));
    if (chmod(dir, 0700) < 0) return ERR;
    TRY(join(tmp, dir, "/latest-transcript.new"));
    TRY(join(final, dir, "/latest-transcript.txt"));
    return replace_file(tmp, final, text, len);
}

/* wave.open() + has_audio(): 1 speech, 0 silence/too short, -1 malformed or wrong format. */
struct riff { int fd; uint64_t size, pos, file_size; };

static size_t pread_full(int fd, unsigned char *buf, size_t n, uint64_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, buf + got, n - got, (off_t)(off + got));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        got += (size_t)r;
    }
    return got;
}

static size_t riff_read(struct riff *r, unsigned char *buf, size_t n)
{
    if (r->pos >= r->size) return 0;
    if (n > r->size - r->pos) n = (size_t)(r->size - r->pos);
    const size_t got = pread_full(r->fd, buf, n, 8 + r->pos);
    r->pos += got;
    if (r->pos == r->size && (r->size & 1)) {
        unsigned char pad;
        r->pos += pread_full(r->fd, &pad, 1, 8 + r->pos);
    }
    return got;
}

struct chunk { uint64_t size, pos; };

static size_t chunk_read(struct riff *r, struct chunk *c, unsigned char *buf, size_t n)
{
    if (c->pos >= c->size) return 0;
    if (n > c->size - c->pos) n = (size_t)(c->size - c->pos);
    const size_t got = riff_read(r, buf, n);
    c->pos += got;
    if (c->pos == c->size && (c->size & 1)) {
        unsigned char pad;
        c->pos += riff_read(r, &pad, 1);
    }
    return got;
}

static int has_audio(const char *path)
{
    static const unsigned char PCM_GUID[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71};
    unsigned char head[40];
    struct stat st;
    struct riff r;
    int fmt = 0, data = 0, rc = -1;
    unsigned channels = 0, rate = 0, sample_bits = 0;
    uint64_t frames = 0;
    struct chunk d = {0, 0};
    do r.fd = open(path, O_RDONLY | O_CLOEXEC); while (r.fd < 0 && errno == EINTR);
    if (r.fd < 0) return -1;
    if (fstat(r.fd, &st) < 0 || S_ISDIR(st.st_mode) || pread_full(r.fd, head, 8, 0) < 8 || memcmp(head, "RIFF", 4))
        goto done;
    r.size = head[4] | head[5] << 8 | head[6] << 16 | (uint64_t)head[7] << 24;
    r.pos = 0;
    if (riff_read(&r, head, 4) != 4 || memcmp(head, "WAVE", 4)) goto done;
    for (;;) {
        unsigned char id[8];
        if (riff_read(&r, id, 4) < 4) break;
        if (riff_read(&r, id + 4, 4) < 4) break;
        struct chunk c = {id[4] | id[5] << 8 | id[6] << 16 | (uint64_t)id[7] << 24, 0};
        if (!memcmp(id, "fmt ", 4)) {
            if (chunk_read(&r, &c, head, 14) < 14) goto done;
            const unsigned tag = head[0] | head[1] << 8;
            channels = head[2] | head[3] << 8;
            rate = head[4] | head[5] << 8 | head[6] << 16 | (unsigned)head[7] << 24;
            if (tag != 1 && tag != 0xFFFE) goto done;
            if (chunk_read(&r, &c, head, 2) < 2) goto done;
            sample_bits = head[0] | head[1] << 8;
            if (tag == 0xFFFE && (chunk_read(&r, &c, head, 8) < 8 || chunk_read(&r, &c, head, 16) < 16 ||
                                  memcmp(head, PCM_GUID, 16)))
                goto done;
            if ((sample_bits + 7) / 8 == 0 || channels == 0) goto done;
            fmt = 1;
        } else if (!memcmp(id, "data", 4)) {
            if (!fmt) goto done;
            frames = c.size / (channels * ((sample_bits + 7) / 8));
            d = c;
            data = 1;
            break;
        }
        /* chunk.skip(): seek within the RIFF chunk; beyond its end is an error. */
        uint64_t skip = c.size - c.pos + (c.size & 1);
        if (r.pos + skip > r.size) goto done;
        r.pos += skip;
    }
    if (!fmt || !data || channels != 1 || (sample_bits + 7) / 8 != 2 || rate != 16000) goto done;
    if (frames > 16000 * (LIMIT + 2)) goto done;         /* Recording too long */
    r.file_size = (uint64_t)st.st_size;
    uint64_t bytes = frames * 2;                         /* one chunk.read(nframes * 2) */
    if (bytes > r.size - (r.pos < r.size ? r.pos : r.size)) bytes = r.pos < r.size ? r.size - r.pos : 0;
    if (bytes > d.size) bytes = d.size;
    const uint64_t offset = 8 + r.pos;
    if (offset >= r.file_size) bytes = 0;
    else if (bytes > r.file_size - offset) bytes = r.file_size - offset;
    if (bytes & 1) goto done;                            /* array('h') of an odd length */
    const uint64_t samples = bytes / 2;
    if (samples < 1600) { rc = 0; goto done; }
    uint64_t sum = 0;
    unsigned peak = 0;
    unsigned char buf[65536];
    for (uint64_t at = 0; at < bytes;) {
        const size_t want = bytes - at < sizeof buf ? (size_t)(bytes - at) : sizeof buf;
        const size_t got = pread_full(r.fd, buf, want, offset + at);
        if (got != want) goto done;
        for (size_t i = 0; i + 1 < got; i += 2) {
            const int16_t x = (int16_t)(buf[i] | buf[i + 1] << 8);
            const unsigned a = x < 0 ? (unsigned)(-(int)x) : (unsigned)x;
            sum += (uint64_t)a * a;
            if (a > peak) peak = a;
        }
        at += got;
    }
    rc = sum >= 2500 * samples && peak >= 150;           /* sqrt(mean) >= 50, exactly */
done:
    close(r.fd);
    return rc;
}

static int rm_tree(int parent, const char *name)
{
    const int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? OK : ERR;
    DIR *dir = fdopendir(fd);
    struct dirent *entry;
    int rc = OK;
    if (!dir) { close(fd); return ERR; }
    while (rc == OK && (entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        if (unlinkat(fd, entry->d_name, 0) == 0 || errno == ENOENT) continue;
        if (errno == EISDIR) rc = rm_tree(fd, entry->d_name);
        else rc = ERR;
        if (rc == OK) rewinddir(dir);
    }
    closedir(dir);
    if (rc == OK && unlinkat(parent, name, AT_REMOVEDIR) < 0 && errno != ENOENT) rc = ERR;
    return rc;
}

/* tempfile.mkdtemp(prefix='claw-dictation-', dir=RUNTIME) */
static int make_temp_dir(char *out)
{
    static const char ALPHABET[] = "abcdefghijklmnopqrstuvwxyz0123456789_";
    for (int attempt = 0; attempt < TMP_MAX; attempt++) {
        unsigned char random[8];
        char name[9];
        if (getrandom(random, sizeof random, 0) != (ssize_t)sizeof random) return ERR;
        for (int i = 0; i < 8; i++) name[i] = ALPHABET[random[i] % 37];
        name[8] = '\0';
        if ((size_t)snprintf(out, PATH_MAX, "%s/claw-dictation-%s", runtime, name) >= PATH_MAX) return ERR;
        if (mkdir(out, 0700) == 0) return OK;
        if (errno != EEXIST) return ERR;
    }
    return ERR;
}

static struct child running;                              /* the worker's `child` */

static int wait_loop(double limit, const char *title, const char *body, int stop_on_finish)
{
    const double began = monotonic();
    double refresh = began + 6;
    while (!child_poll(&running) && !(stop_on_finish && finish_flag) && !cancel_flag) {
        if (stop_on_finish ? monotonic() - began >= limit : monotonic() - began > limit) {
            if (!stop_on_finish) cancel_flag = 1;          /* recognition took over 150 s */
            break;
        }
        if (monotonic() >= refresh) {
            TRY(notice_show(title, body));
            refresh += 6;
        }
        pause_seconds(0.04);
    }
    return OK;
}

static int in_temp_dir(const char *dir)
{
    char audio[PATH_MAX], log_path[PATH_MAX], out[PATH_MAX], err[PATH_MAX], count[16];
    size_t len;
    int code = 1;
    if (chmod(dir, 0700) < 0) return ERR;
    TRY(join(audio, dir, "/microphone.wav"));
    TRY(join(log_path, dir, "/capture.log"));
    TRY(join(out, dir, "/transcript.txt"));
    TRY(join(err, dir, "/inference.log"));
    if (cancel_flag) return OK;
    TRY(save_state("recording", "focus", first_focus, first_len));
    TRY(notice_show("LISTENING", "Tap Mic to finish \xc2\xb7 maximum 45 seconds"));
    int log_fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (log_fd < 0) return ERR;
    snprintf(count, sizeof count, "%d", 16000 * LIMIT);
    char *record[] = {(char *)"pw-record", (char *)"--target", (char *)MIC, (char *)"--rate", (char *)"16000",
                      (char *)"--channels", (char *)"1", (char *)"--format", (char *)"s16",
                      (char *)"--sample-count", count, audio, NULL};
    if (spawn(&running, record, 1, INHERIT, DEVNULL, log_fd, 0) != OK) { close(log_fd); return ERR; }
    int rc = wait_loop(LIMIT, "LISTENING", "Tap Mic to finish \xc2\xb7 maximum 45 seconds", 1);
    if (rc) { close(log_fd); return rc; }
    TRY(stop_child(&running, 1));
    close(log_fd);
    if (cancel_flag) return OK;
    struct stat st;
    const int speech = stat(audio, &st) == 0 ? has_audio(audio) : 0;
    if (speech < 0) return ERR;
    if (!speech) {
        TRY(notice_show("NO SPEECH", "No microphone speech detected."));
        pause_seconds(1.5);
        return OK;
    }
    TRY(save_state("transcribing", "focus", first_focus, first_len));
    TRY(notice_show("RECOGNIZING", "Local processing \xc2\xb7 tap Mic to cancel"));
    for (int gpu = 1; gpu >= 0; gpu--) {
        char *backend[] = {gpu ? gpu_cli : cpu_cli, (char *)"-m", model, (char *)"-t", (char *)"4", (char *)"-p",
                           (char *)"1", (char *)"--vad", (char *)"-vm", vad, (char *)"-l", (char *)"auto",
                           (char *)"-nt", (char *)"-np", (char *)"-f", audio,
                           (char *)(gpu ? "--device" : "-ng"), (char *)(gpu ? "0" : NULL), NULL};
        const int out_fd = open(out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (out_fd < 0) return ERR;
        const int err_fd = open(err, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (err_fd < 0) { close(out_fd); return ERR; }
        rc = spawn(&running, backend, 0, INHERIT, out_fd, err_fd, 0);
        if (rc == OK) rc = wait_loop(150, "RECOGNIZING", "Local processing \xc2\xb7 tap Mic to cancel", 0);
        close(out_fd);
        close(err_fd);
        if (rc) return rc;
        if (cancel_flag) return stop_child(&running, 0);
        code = exit_code(&running);
        running.pid = 0;
        TRY(clean_file(out, text_buf, &len));
        if (len) TRY(retain_text(text_buf, len));
        if (code == 0) break;
    }
    if (code != 0) return ERR;                           /* Local recognition failed */
    TRY(clean_file(out, text_buf, &len));
    if (!len) {
        TRY(notice_show("NO SPEECH", "No microphone speech detected."));
        pause_seconds(1.5);
        return OK;
    }
    TRY(retain_text(text_buf, len));
    if (cancel_flag) return OK;
    TRY(focus(current_focus, &current_len));
    int delivered = 0;
    if (same_focus(first_focus, first_len, current_focus, current_len)) {
        TRY(deliver(text_buf, first_focus, first_len, &delivered));
        if (delivered) {
            TRY(notice_show("TEXT INSERTED", text_buf));
            pause_seconds(1.5);
        }
        return OK;
    }
    /* A changed target requires an explicit Mic confirmation. */
    finish_flag = 0;
    TRY(save_state("review", "text", text_buf, len));
    TRY(notice_show("TEXT READY \xc2\xb7 RETURN TO ORIGINAL FIELD", text_buf));
    const double began = monotonic();
    double refresh = began + 6;
    while (!finish_flag && !cancel_flag && monotonic() - began < 30) {
        if (monotonic() >= refresh) {
            TRY(notice_show("TEXT READY \xc2\xb7 RETURN TO ORIGINAL FIELD", text_buf));
            refresh += 6;
        }
        pause_seconds(0.04);
    }
    if (finish_flag && !cancel_flag) TRY(deliver(text_buf, first_focus, first_len, &delivered));
    return OK;
}

static int worker_body(void)
{
    char dir[PATH_MAX];
    TRY(save_state("starting", NULL, NULL, 0));
    TRY(focus(first_focus, &first_len));
    if (cancel_flag) return OK;
    if (!first_len || is_launcher(first_focus, first_len))
        return notice_show("SELECT A TEXT FIELD", "Open a text field, then tap Mic.");
    TRY(make_temp_dir(dir));
    const int rc = in_temp_dir(dir);                      /* the directory is removed on every exit */
    char *slash = strrchr(dir, '/');
    *slash = '\0';
    const int parent = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    *slash = '/';
    const int cleaned = parent < 0 ? ERR : rm_tree(parent, slash + 1);
    if (parent >= 0) close(parent);
    return rc ? rc : cleaned;
}

static void on_signal(int sig)
{
    if (sig == SIGUSR1) finish_flag = 1;
    else cancel_flag = 1;
}

static int worker(void)
{
    char lock_path[PATH_MAX];
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    if (join(lock_path, runtime, "/claw-dictation.worker.lock")) return 1;
    int lock = open(lock_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (lock < 0) return 1;
    while (flock(lock, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EINTR) continue;
        close(lock);
        return errno == EWOULDBLOCK ? 0 : 1;
    }
    int rc = worker_body();
    if (rc == ERR) {
        rc = notice_show("DICTATION UNAVAILABLE", "Check the microphone and try again.");
        if (rc == OK) pause_seconds(1.5);
        rc = rc ? FATAL : ERR;
    }
    /* finally: an exception here skips the remaining clean-up, like Python */
    if (stop_child(&running, 0) != OK) return 1;
    struct state st;
    read_state(&st);
    if (st.has_pid && st.pid_ok && st.pid_number && st.pid == getpid() && unlink(state_path) < 0 && errno != ENOENT) return 1;
    close(lock);
    if (notice_close() != OK) return 1;
    return rc == FATAL ? 1 : 0;
}

/* ------------------------------------------------------------------- main */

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

int main(int argc, char **argv)
{
    const char *root = "", *xdg = getenv("XDG_RUNTIME_DIR");
    char lock_path[PATH_MAX];
    for (int fd = 0; fd < 3; fd++)
        if (fcntl(fd, F_GETFD) < 0) open("/dev/null", O_RDWR);
    syscall(SYS_close_range, 3U, ~0U, CLOSE_RANGE_CLOEXEC);   /* close_fds=True for children */
    coerce_c_locale();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGXFSZ, SIG_IGN);
    if (getuid() != 1000) {
        fputs("Run dictation as claw\n", stderr);
        return 1;
    }
    umask(077);
    if (!getauxval(AT_SECURE) && getenv("CLAW_DICTATION_ROOT")) root = getenv("CLAW_DICTATION_ROOT");
    if (xdg) snprintf(runtime, sizeof runtime, "%s", *xdg ? xdg : ".");
    else snprintf(runtime, sizeof runtime, "/run/user/%u", (unsigned)getuid());
    if (join(state_path, runtime, "/claw-dictation.json") || join(state_new, runtime, "/claw-dictation.new") ||
        join(home, root, "/home/claw") || join(model, home, "/.local/share/claw-speech/models/ggml-large-v3-turbo-q5_0.bin") ||
        join(vad, home, "/.local/share/claw-speech/models/ggml-silero-v6.2.0.bin") ||
        join(gpu_cli, root, GPU) || join(cpu_cli, root, CPU) || join(lock_path, runtime, "/claw-dictation.launch.lock"))
        return 1;
    ssize_t self = readlink("/proc/self/exe", self_path, sizeof self_path - 1);
    if (self < 0) return 1;
    self_path[self] = '\0';
    if (self > 10 && !strcmp(self_path + self - 10, " (deleted)")) self_path[self - 10] = '\0';

    const char *action = argc > 1 ? argv[1] : "toggle";
    if (*root && argc == 3 && !strcmp(action, "test-has-audio")) {   /* test hooks, CLAW_DICTATION_ROOT only */
        const int speech = has_audio(argv[2]);
        puts(speech < 0 ? "Error" : speech ? "True" : "False");
        return 0;
    }
    if (*root && argc == 3 && !strcmp(action, "test-clean")) {
        size_t len;
        if (clean_file(argv[2], text_buf, &len) != OK) puts("Error");
        else printf("[%s]\n", text_buf);
        return 0;
    }
    if (!strcmp(action, "worker")) return worker();
    if (strcmp(action, "toggle") && strcmp(action, "cancel")) {
        fputs("Use toggle or cancel\n", stderr);
        return 1;
    }
    const int lock = open(lock_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (lock < 0) {
        perror(lock_path);
        return 1;
    }
    while (flock(lock, LOCK_EX) < 0)
        if (errno != EINTR) return 1;
    struct state st;
    read_state(&st);
    if (is_worker(&st)) {
        int sig = SIGUSR2;
        if (strcmp(action, "cancel")) {
            if (!st.has_phase) return 1;                 /* KeyError */
            sig = strcmp(st.phase, "transcribing") ? SIGUSR1 : SIGUSR2;
        }
        return kill((pid_t)st.pid, sig) < 0 ? 1 : 0;
    }
    if (unlink(state_path) < 0 && errno != ENOENT) return 1;
    if (!strcmp(action, "cancel")) return 0;
    struct child c;
    char *worker_argv[] = {self_path, (char *)"worker", NULL};
    if (spawn(&c, worker_argv, 0, DEVNULL, DEVNULL, DEVNULL, 1) != OK) return 1;
    /* Serialize subsequent taps until the worker advertises its PID/state. */
    const double end = monotonic() + 2.5;
    while (monotonic() < end) {
        read_state(&st);
        if (is_worker(&st) || child_poll(&c)) return 0;
        pause_seconds(0.02);
    }
    return stop_child(&c, 0) == OK ? 0 : 1;
}
