/* claw-wait-signals: wait until a process has blocked the given signals.
 *
 * Usage: claw-wait-signals PID SIGNAL...     (SIGNAL: USR1, SIGUSR2, RTMIN, RTMIN+2, 10, ...)
 *
 * wvkbd blocks SIGUSR1, SIGUSR2 and SIGRTMIN only after its Wayland/font setup,
 * so the keyboard scripts wait for that before signalling it. Polls
 * thread status every 20 ms for up to 4 s. Exit 0 once every thread blocks
 * every requested signal; exit 1 on
 * timeout, a vanished process, unreadable/malformed status or bad arguments.
 * CLAW_WAIT_SIGNALS_PROC replaces /proc (tests only).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static const struct { const char *name; int num; } NAMES[] = {
    {"HUP", SIGHUP}, {"INT", SIGINT}, {"QUIT", SIGQUIT}, {"ILL", SIGILL},
    {"TRAP", SIGTRAP}, {"ABRT", SIGABRT}, {"BUS", SIGBUS}, {"FPE", SIGFPE},
    {"KILL", SIGKILL}, {"USR1", SIGUSR1}, {"SEGV", SIGSEGV}, {"USR2", SIGUSR2},
    {"PIPE", SIGPIPE}, {"ALRM", SIGALRM}, {"TERM", SIGTERM}, {"CHLD", SIGCHLD},
    {"CONT", SIGCONT}, {"STOP", SIGSTOP}, {"TSTP", SIGTSTP}, {"TTIN", SIGTTIN},
    {"TTOU", SIGTTOU}, {"URG", SIGURG}, {"XCPU", SIGXCPU}, {"XFSZ", SIGXFSZ},
    {"VTALRM", SIGVTALRM}, {"PROF", SIGPROF}, {"WINCH", SIGWINCH}, {"IO", SIGIO},
    {"PWR", SIGPWR}, {"SYS", SIGSYS},
};

static int parse_number(const char *s, long *out)
{
    long value = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || value > 100000000) return 0;
        value = value * 10 + (*s - '0');
    }
    *out = value;
    return 1;
}

static int parse_signal(const char *s)
{
    long n = 0;
    if (!strncmp(s, "SIG", 3)) s += 3;
    if (parse_number(s, &n)) return n >= 1 && n <= 64 ? (int)n : -1;
    if (!strncmp(s, "RTMIN", 5) || !strncmp(s, "RTMAX", 5)) {
        const int max = s[4] == 'X';
        const char *rest = s + 5;
        if (*rest && (*rest != (max ? '-' : '+') || !parse_number(rest + 1, &n))) return -1;
        n = max ? SIGRTMAX - n : SIGRTMIN + n;
        return n >= SIGRTMIN && n <= SIGRTMAX ? (int)n : -1;
    }
    for (size_t i = 0; i < sizeof NAMES / sizeof *NAMES; i++)
        if (!strcmp(s, NAMES[i].name)) return NAMES[i].num;
    return -1;
}

/* Strict UTF-8 as Python's decoder (no overlongs, surrogates or > U+10FFFF). */
static int utf8_valid(const unsigned char *s, size_t n)
{
    for (size_t i = 0; i < n;) {
        unsigned char c = s[i], lo = 0x80, hi = 0xBF;
        size_t need;
        if (c < 0x80) { i++; continue; }
        if (c >= 0xC2 && c <= 0xDF) need = 1;
        else if (c >= 0xE0 && c <= 0xEF) { need = 2; if (c == 0xE0) lo = 0xA0; if (c == 0xED) hi = 0x9F; }
        else if (c >= 0xF0 && c <= 0xF4) { need = 3; if (c == 0xF0) lo = 0x90; if (c == 0xF4) hi = 0x8F; }
        else return 0;
        if (n - i - 1 < need || s[i + 1] < lo || s[i + 1] > hi) return 0;
        for (size_t k = 2; k <= need; k++)
            if (s[i + k] < 0x80 || s[i + k] > 0xBF) return 0;
        i += need + 1;
    }
    return 1;
}

/* Length of a Python str.isspace() character at s[i], or 0. */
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

static int next_token(const unsigned char *s, size_t n, size_t *pos, size_t *start, size_t *len)
{
    size_t i = *pos, w;
    while (i < n && (w = py_space(s, n, i))) i += w;
    if (i >= n) return 0;
    *start = i;
    while (i < n && !py_space(s, n, i)) i++;
    *len = i - *start;
    *pos = i;
    return 1;
}

/* Python int(text, 16): optional sign and 0x prefix, single underscores between digits. */
static int parse_hex(const unsigned char *s, size_t n, uint64_t *out)
{
    uint64_t value = 0;
    size_t i = 0;
    int digits = 0, negative = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
    if (i + 1 < n && s[i] == '0' && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        i += 2;
        if (i < n && s[i] == '_') i++;
    }
    for (; i < n; i++) {
        unsigned d;
        if (s[i] == '_' && digits && i + 1 < n && s[i + 1] != '_') continue;
        if (s[i] >= '0' && s[i] <= '9') d = s[i] - '0';
        else if ((s[i] | 0x20) >= 'a' && (s[i] | 0x20) <= 'f') d = (s[i] | 0x20) - 'a' + 10;
        else return 0;
        if (value >> 60) return 0;
        value = value << 4 | d;
        digits++;
    }
    if (!digits || (negative && value)) return 0;
    *out = value;
    return 1;
}

/* 1: mask blocked, 0: not yet, -1: error, -2: vanished before open. */
static int status_blocked(const char *path, uint64_t mask)
{
    FILE *f = fopen(path, "r");
    if (!f) return errno == ENOENT || errno == ESRCH ? -2 : -1;
    char *line = NULL;
    size_t cap = 0;
    int result = -1;
    while (getline(&line, &cap, f) >= 0) {
        size_t len = strlen(line), tpos = 0, ts, tl;
        if (!utf8_valid((unsigned char *)line, len)) break;
        if (len < 7 || memcmp(line, "SigBlk:", 7)) continue;
        uint64_t value;
        if (!next_token((unsigned char *)line, len, &tpos, &ts, &tl) ||
            !next_token((unsigned char *)line, len, &tpos, &ts, &tl) ||
            !parse_hex((unsigned char *)line + ts, tl, &value)) break;
        result = (value & mask) == mask;
        break;
    }
    if (ferror(f)) result = errno == ESRCH || errno == ENOENT ? -2 : -1;
    free(line);
    fclose(f);
    return result;
}

static int compare_tid(const void *a, const void *b)
{
    unsigned long x = *(const unsigned long *)a, y = *(const unsigned long *)b;
    return (x > y) - (x < y);
}

static int blocked(const char *pid, uint64_t mask)
{
    char path[4096];
    if ((size_t)snprintf(path, sizeof path, "%s/task", pid) >= sizeof path) return -1;
    DIR *tasks = opendir(path);
    if (!tasks) return 0;
    unsigned long *seen = NULL;
    size_t count = 0, capacity = 0;
    int result = -1;
    struct dirent *entry;
    for (errno = 0; (entry = readdir(tasks)); errno = 0) {
        const char *tid = entry->d_name;
        if (!*tid || tid[strspn(tid, "0123456789")]) continue;
        if ((size_t)snprintf(path, sizeof path, "%s/task/%s/status", pid, tid) >= sizeof path) {
            result = -1;
            break;
        }
        int state = status_blocked(path, mask);
        result = state == -2 ? 0 : state;
        if (result != 1) break;
        if (count == capacity) {
            capacity = capacity ? capacity * 2 : 32;
            unsigned long *tmp = reallocarray(seen, capacity, sizeof *seen);
            if (!tmp) { result = -1; break; }
            seen = tmp;
        }
        seen[count++] = strtoul(tid, NULL, 10);
    }
    if (!entry && errno) result = -1;
    if (result == 1) {
        qsort(seen, count, sizeof *seen, compare_tid);
        rewinddir(tasks);
        for (errno = 0; (entry = readdir(tasks)); errno = 0) {
            const char *tid = entry->d_name;
            if (!*tid || tid[strspn(tid, "0123456789")]) continue;
            unsigned long id = strtoul(tid, NULL, 10);
            if (!bsearch(&id, seen, count, sizeof *seen, compare_tid)) { result = 0; break; }
        }
        if (!entry && errno) result = -1;
    }
    free(seen);
    closedir(tasks);
    return result;
}

static int live_start(const char *pid, unsigned long long *start)
{
    char path[4096], buf[4096];
    if ((size_t)snprintf(path, sizeof path, "%s/stat", pid) >= sizeof path) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    int ok = !ferror(f);
    fclose(f);
    buf[n] = '\0';
    char *p = strrchr(buf, ')');
    if (!ok || !p || p[1] != ' ' || !p[2] || strchr("ZXx", p[2]) || p[3] != ' ') return 0;
    char *save, *end;
    p = strtok_r(p + 4, " \n", &save);
    for (int field = 4; p && field < 22; field++) p = strtok_r(NULL, " \n", &save);
    if (!p || *p < '0' || *p > '9') return 0;
    errno = 0;
    *start = strtoull(p, &end, 10);
    return !errno && !*end;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    const char *proc = getenv("CLAW_WAIT_SIGNALS_PROC");
    char path[4096];
    uint64_t mask = 0;
    long pid;
    if (argc < 3 || !parse_number(argv[1], &pid)) {
        fputs("usage: claw-wait-signals PID SIGNAL...\n", stderr);
        return 1;
    }
    for (int i = 2; i < argc; i++) {
        int sig = parse_signal(argv[i]);
        if (sig < 0) {
            fprintf(stderr, "claw-wait-signals: unknown signal %s\n", argv[i]);
            return 1;
        }
        mask |= UINT64_C(1) << (sig - 1);
    }
    if (!proc) proc = "/proc";
    if ((size_t)snprintf(path, sizeof path, "%s/%ld", proc, pid) >= sizeof path)
        return 1;
    struct pollfd target = { .fd = -1, .events = POLLIN };
    if (strcmp(proc, "/proc") == 0) {
        target.fd = (int)syscall(SYS_pidfd_open, pid, 0);
        if (target.fd < 0) return 1;
    }
    unsigned long long initial, current;
    if (!live_start(path, &initial)) return 1;
    const double end = now() + 4;
    while (now() < end) {
        int state = blocked(path, mask);
        if (!live_start(path, &current) || current != initial) return 1;
        if (poll(&target, 1, state ? 0 : 20) != 0) return 1;
        if (state) return state > 0 ? 0 : 1;
    }
    return 1;
}
