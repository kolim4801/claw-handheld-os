/*
 * claw-miracast-panel - darken the handheld panel only while a Miracast video
 * stream is live.  C rewrite of the Python claw-miracast-panel with the same
 * command line: claw-miracast-panel status|watch|restore.
 *
 *  watch    the runit daemon: dim (save brightness to
 *           /run/claw-miracast-original-brightness, fallback max/2, write 0)
 *           only while
 *             a) a process whose cmdline is exactly "gnome-network-displays"
 *                runs with effective user claw (pgrep -u claw -f
 *                '^gnome-network-displays$', highest pid wins like pids[-1]),
 *             b) its last "state ND_SINK_STATE_*" line in
 *                ~claw/.local/state/claw/screencast.log tagged
 *                "(gnome-network-displays:<pid>)" says ND_SINK_STATE_STREAMING,
 *             c) a Wi-Fi Direct group is up, and
 *             d) /etc/claw-miracast-panel-dim-enabled exists;
 *           otherwise restore.  Re-check every 1 s while that process exists
 *           or the panel is dark, otherwise sleep until inotify reports a
 *           write/create/move-in of screencast.log in its directory.
 *           SIGTERM/SIGINT restore and exit 0.
 *  status   one line: pid=.. state=.. p2p=.. dim_enabled=.. brightness=..
 *  restore  write the saved brightness back and remove the saved file.
 *
 * Differences from the Python original:
 *  - (c) is read from sysfs instead of NetworkManager: any
 *    /sys/class/net/p2p-* interface with operstate "up".  The p2p-<if>-<n>
 *    group interface exists only while a P2P group is formed and is "up" once
 *    the link is authorised; NM reports ACTIVATED slightly later (after IP
 *    configuration), which never matters because (b) needs RTSP over that IP.
 *  - the log is read incrementally: file offset, inode and a line scanner state
 *    are kept; a new inode, a shrunken file or a new pid restarts from byte 0.
 *    A truncate-and-regrow past the old offset between two checks is not seen
 *    (the log is only ever appended).  Lines split on the same separators as
 *    str.splitlines() (\n \r \v \f \x1c-\x1e, U+0085, U+2028, U+2029).
 *  - the 1 s re-check is deadline-based; Python restarted its 1 s timeout on
 *    every unrelated inotify event in the directory (e.g. session.log writes).
 *  - all queued inotify events are drained per wakeup (one check per burst).
 *  - the inotify watch is re-armed when the directory appears/reappears; the
 *    Python fell back to 1 s polling forever (or slept forever after the
 *    directory was deleted).
 *  - runtime errors (unreadable files, bad saved value) are printed once to
 *    stderr and retried every 1 s instead of a traceback + runit restart;
 *    status/restore print "claw-miracast-panel: <message>" and exit 1 instead
 *    of a traceback.
 *  - state names longer than 127 characters are truncated in status output.
 *
 * Overrides (tests, harmless runs): CLAW_SYSFS_ROOT (/sys), CLAW_PROC_ROOT
 * (/proc), CLAW_STATE_DIR (/home/claw/.local/state/claw), CLAW_RUN_DIR
 * (/run), CLAW_ETC_DIR (/etc), CLAW_MIRACAST_USER (claw), CLAW_DRY_RUN=1
 * (print brightness/saved-file writes and removals instead of doing them).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MP_GND "gnome-network-displays"
#define MP_LITERAL "state ND_SINK_STATE_"
#define MP_PREFIX "ND_SINK_STATE_"
#define MP_STREAMING "ND_SINK_STATE_STREAMING"
#define MP_LOG_NAME "screencast.log"
#define MP_SAVED_NAME "claw-miracast-original-brightness"
#define MP_FLAG_NAME "claw-miracast-panel-dim-enabled"
#define MP_RECHECK_NS 1000000000LL
#define MP_STATE_MAX 128
#define MP_MARKER_MAX 64
#define MP_LIT_LEN (sizeof MP_LITERAL - 1)

/* ---- time / env ----------------------------------------------------------- */

static int64_t mp_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static const char *mp_env(const char *name, const char *fallback)
{
    const char *v = getenv(name);
    return v && *v ? v : fallback;
}

/* ---- Python-style error messages -------------------------------------------- */

typedef struct { char *s; size_t n, cap; } mp_str;

static void mp_add(mp_str *b, const char *s, size_t l)
{
    if (b->cap == 0 || b->n + 1 >= b->cap)
        return;
    if (l > b->cap - 1 - b->n)
        l = b->cap - 1 - b->n;
    memcpy(b->s + b->n, s, l);
    b->n += l;
    b->s[b->n] = '\0';
}

static void mp_adds(mp_str *b, const char *s) { mp_add(b, s, strlen(s)); }

__attribute__((format(printf, 2, 3)))
static void mp_addf(mp_str *b, const char *fmt, ...)
{
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(t, sizeof t, fmt, ap);
    va_end(ap);
    if (m > 0)
        mp_add(b, t, (size_t)m < sizeof t ? (size_t)m : sizeof t - 1);
}

static void mp_addrepr(mp_str *b, const char *s, size_t n)
{
    char q = (memchr(s, '\'', n) && !memchr(s, '"', n)) ? '"' : '\'';
    mp_add(b, &q, 1);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\' || c == (unsigned char)q) { mp_add(b, "\\", 1); mp_add(b, s + i, 1); }
        else if (c == '\n') mp_adds(b, "\\n");
        else if (c == '\r') mp_adds(b, "\\r");
        else if (c == '\t') mp_adds(b, "\\t");
        else if (c < 0x20 || c == 0x7f) mp_addf(b, "\\x%02x", c);
        else mp_add(b, s + i, 1);
    }
    mp_add(b, &q, 1);
}

static void mp_oserror(mp_str *b, int e, const char *path)
{
    mp_addf(b, "[Errno %d] %s", e, strerror(e));
    if (path) {
        mp_adds(b, ": ");
        mp_addrepr(b, path, strlen(path));
    }
}

/* ---- small file helpers ------------------------------------------------------ */

static int mp_isspace(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f);
}

static void mp_strip(const char **s, size_t *n)
{
    while (*n && mp_isspace((unsigned char)**s)) { (*s)++; (*n)--; }
    while (*n && mp_isspace((unsigned char)(*s)[*n - 1])) (*n)--;
}

static int mp_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int mp_read_text(int dirfd, const char *path, char *buf, size_t size, mp_str *err)
{
    int fd = openat(dirfd, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err)
            mp_oserror(err, errno, path);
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
            if (err)
                mp_oserror(err, e, NULL);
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

/* int(text): whitespace, sign, digits with single underscores. */
static int mp_parse_int(const char *s, size_t n, long long *out)
{
    mp_strip(&s, &n);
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

/* int(path.read_text().strip()) when strip, else int(path.read_text()). */
static int mp_read_int(const char *path, int strip, long long *v, mp_str *err)
{
    char buf[256];
    int r = mp_read_text(AT_FDCWD, path, buf, sizeof buf, err);
    if (r < 0)
        return -1;
    const char *s = buf;
    size_t n = (size_t)r;
    if (strip)
        mp_strip(&s, &n);
    if (mp_parse_int(s, n, v) == 0)
        return 0;
    mp_adds(err, "invalid literal for int() with base 10: ");
    mp_addrepr(err, s, n);
    return -1;
}

/* ---- context ------------------------------------------------------------------- */

typedef struct {
    /* "(gnome-network-displays:<pid>)" and the literal, with KMP tables */
    char marker[MP_MARKER_MAX];
    unsigned char marker_fail[MP_MARKER_MAX], lit_fail[MP_LIT_LEN];
    unsigned marker_len;
    /* current (possibly unfinished) line */
    unsigned mk, sk;
    unsigned char capt, line_marker, line_state, p1, p2;
    char lstate[MP_STATE_MAX];
    unsigned lstate_len;
    /* last complete line carrying the marker and a state */
    char state[MP_STATE_MAX];
    unsigned state_len;
    unsigned char have_state;
    /* file position */
    unsigned char bound;
    long pid;
    dev_t dev;
    ino_t ino;
    off_t off;
} mp_log;

typedef struct {
    char brightness[PATH_MAX], max_brightness[PATH_MAX], net[PATH_MAX], proc[PATH_MAX];
    char state_dir[PATH_MAX], log_path[PATH_MAX], saved[PATH_MAX], dim_flag[PATH_MAX];
    const char *user;
    uid_t uid;
    int uid_ok;
    int dry_run;
    long gnd_pid;              /* last pid found: only higher pids need a look */
    int ino_fd, dir_wd;
    FILE *out;
    mp_log log;
} mp_ctx;

static int mp_join(char *out, const char *a, const char *b)
{
    int w = snprintf(out, PATH_MAX, "%s%s", a, b);
    return w > 0 && w < PATH_MAX ? 0 : -1;
}

static int mp_ctx_init(mp_ctx *c)
{
    memset(c, 0, sizeof *c);
    c->ino_fd = c->dir_wd = -1;
    c->out = stdout;
    const char *sys = mp_env("CLAW_SYSFS_ROOT", "/sys");
    const char *state = mp_env("CLAW_STATE_DIR", "/home/claw/.local/state/claw");
    const char *dry = getenv("CLAW_DRY_RUN");
    c->user = mp_env("CLAW_MIRACAST_USER", "claw");
    c->dry_run = dry && *dry && strcmp(dry, "0") != 0;
    return mp_join(c->brightness, sys, "/class/backlight/intel_backlight/brightness") |
           mp_join(c->max_brightness, sys, "/class/backlight/intel_backlight/max_brightness") |
           mp_join(c->net, sys, "/class/net") |
           mp_join(c->proc, mp_env("CLAW_PROC_ROOT", "/proc"), "") |
           mp_join(c->state_dir, state, "") |
           mp_join(c->log_path, state, "/" MP_LOG_NAME) |
           mp_join(c->saved, mp_env("CLAW_RUN_DIR", "/run"), "/" MP_SAVED_NAME) |
           mp_join(c->dim_flag, mp_env("CLAW_ETC_DIR", "/etc"), "/" MP_FLAG_NAME);
}

/* ---- gnd_pid(): pgrep -u <user> -f '^gnome-network-displays$' | tail -1 ---------- */

static int mp_is_gnd(const mp_ctx *c, int procfd, const char *pid)
{
    char rel[64], buf[1024];
    snprintf(rel, sizeof rel, "%s/cmdline", pid);
    int fd = openat(procfd, rel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    ssize_t n;
    do n = read(fd, buf, sizeof MP_GND + 1); while (n < 0 && errno == EINTR);
    close(fd);
    /* argv joined by spaces must equal the name: one argument, nothing after. */
    const ssize_t len = (ssize_t)sizeof MP_GND - 1;
    if (n < len || memcmp(buf, MP_GND, (size_t)len) != 0 ||
        !(n == len || (n == len + 1 && buf[len] == '\0')))
        return 0;

    snprintf(rel, sizeof rel, "%s/status", pid);
    int r = mp_read_text(procfd, rel, buf, sizeof buf, NULL);
    if (r < 0)
        return 0;
    const char *u = strstr(buf, "\nUid:");
    if (!u)
        return 0;
    char *end;
    strtoul(u + 5, &end, 10);                       /* real uid */
    unsigned long euid = strtoul(end, &end, 10);    /* effective uid (pgrep -u) */
    return (uid_t)euid == c->uid;
}

static long mp_find_gnd(mp_ctx *c)
{
    static char buf[32768] __attribute__((aligned(8)));
    if (!c->uid_ok) {
        char *end;
        unsigned long v = strtoul(c->user, &end, 10);
        if (*c->user && !*end) {
            c->uid = (uid_t)v;
            c->uid_ok = 1;
        } else {
            struct passwd *pw = getpwnam(c->user);
            if (!pw)
                return 0; /* pgrep: invalid user name -> no pids */
            c->uid = pw->pw_uid;
            c->uid_ok = 1;
        }
    }
    int pfd = open(c->proc, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0)
        return 0;
    long best = 0;
    char name[24];
    if (c->gnd_pid > 0) {
        snprintf(name, sizeof name, "%ld", c->gnd_pid);
        if (mp_is_gnd(c, pfd, name))
            best = c->gnd_pid;
    }
    ssize_t n;
    while ((n = getdents64(pfd, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0; off < n;) {
            struct dirent64 *d = (struct dirent64 *)(void *)(buf + off);
            off += d->d_reclen;
            const char *p = d->d_name;
            long pid = 0;
            if (*p < '1' || *p > '9')
                continue;
            for (; *p >= '0' && *p <= '9' && pid < 100000000L; p++)
                pid = pid * 10 + (*p - '0');
            if (*p || pid <= best)
                continue;
            if (mp_is_gnd(c, pfd, d->d_name))
                best = pid;
        }
    }
    close(pfd);
    c->gnd_pid = best;
    return best;
}

/* ---- last_stream_state(pid): incremental screencast.log scanner -------------- */

static void mp_kmp_build(const char *p, unsigned n, unsigned char *fail)
{
    unsigned k = 0;
    fail[0] = 0;
    for (unsigned i = 1; i < n; i++) {
        while (k > 0 && p[i] != p[k])
            k = fail[k - 1];
        if (p[i] == p[k])
            k++;
        fail[i] = (unsigned char)k;
    }
}

static unsigned mp_kmp_step(const char *p, const unsigned char *fail, unsigned k, unsigned char b)
{
    while (k > 0 && (unsigned char)p[k] != b)
        k = fail[k - 1];
    if ((unsigned char)p[k] == b)
        k++;
    return k;
}

static void mp_log_reset(mp_log *L, long pid)
{
    memset(L, 0, sizeof *L);
    L->pid = pid;
    int n = snprintf(L->marker, sizeof L->marker, "(" MP_GND ":%ld)", pid);
    L->marker_len = n > 0 && (size_t)n < sizeof L->marker ? (unsigned)n : 0;
    if (L->marker_len)
        mp_kmp_build(L->marker, L->marker_len, L->marker_fail);
    mp_kmp_build(MP_LITERAL, MP_LIT_LEN, L->lit_fail);
}

static void mp_line_end(mp_log *L)
{
    if (L->line_marker && L->line_state) {
        memcpy(L->state, L->lstate, L->lstate_len);
        L->state_len = L->lstate_len;
        L->have_state = 1;
    }
    L->mk = L->sk = 0;
    L->capt = L->line_marker = L->line_state = 0;
    L->lstate_len = 0;
}

static int mp_state_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || c == '_';
}

/*
 * Per line: does it contain the marker, and the first match of
 * r'state (ND_SINK_STATE_[A-Z_]+)'?  Streaming, so chunks may split anywhere.
 */
static void mp_scan(mp_log *L, const unsigned char *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = b[i];
        int sep = c == '\n' || c == '\r' || c == '\v' || c == '\f' ||
                  (c >= 0x1c && c <= 0x1e) ||
                  (c == 0x85 && L->p1 == 0xc2) ||
                  ((c == 0xa8 || c == 0xa9) && L->p1 == 0x80 && L->p2 == 0xe2);
        if (sep) {
            mp_line_end(L);
            L->p1 = L->p2 = 0;
            continue;
        }
        L->p2 = L->p1;
        L->p1 = c;
        int literal = 0;
        if (L->capt == 2) {
            if (!mp_state_char(c))
                L->capt = 0;
            else if (L->lstate_len < MP_STATE_MAX - 1)
                L->lstate[L->lstate_len++] = (char)c;
        } else if (L->capt == 1) {
            if (mp_state_char(c)) {
                memcpy(L->lstate, MP_PREFIX, sizeof MP_PREFIX - 1);
                L->lstate_len = sizeof MP_PREFIX - 1;
                L->lstate[L->lstate_len++] = (char)c;
                L->line_state = 1;
                L->capt = 2;
            } else {
                L->capt = 0;
                literal = 1;
            }
        } else if (!L->line_state) {
            literal = 1;
        }
        if (literal) {
            L->sk = mp_kmp_step(MP_LITERAL, L->lit_fail, L->sk, c);
            if (L->sk == MP_LIT_LEN) {
                L->capt = 1;
                L->sk = L->lit_fail[MP_LIT_LEN - 1];
            }
        }
        if (!L->line_marker && L->marker_len) {
            L->mk = mp_kmp_step(L->marker, L->marker_fail, L->mk, c);
            if (L->mk == L->marker_len)
                L->line_marker = 1;
        }
    }
}

/* State as Python would see it now (an unfinished last line counts too). */
static int mp_log_current(const mp_log *L, char *out, size_t size)
{
    const char *s;
    unsigned n;
    if (L->line_marker && L->line_state) { s = L->lstate; n = L->lstate_len; }
    else if (L->have_state) { s = L->state; n = L->state_len; }
    else return 0;
    if (n >= size)
        n = (unsigned)size - 1;
    memcpy(out, s, n);
    out[n] = '\0';
    return 1;
}

/* 1 + state name, 0 = None, -1 = read error (Python would raise). */
static int mp_stream_state(mp_ctx *c, long pid, char *state, size_t size, mp_str *err)
{
    static unsigned char buf[16384];
    struct stat st;
    if (pid <= 0 || stat(c->log_path, &st) < 0 || !S_ISREG(st.st_mode))
        return 0;
    mp_log *L = &c->log;
    if (!L->bound || L->pid != pid || L->dev != st.st_dev || L->ino != st.st_ino ||
        st.st_size < L->off) {
        mp_log_reset(L, pid);
        L->dev = st.st_dev;
        L->ino = st.st_ino;
        L->bound = 1;
    }
    if (st.st_size > L->off) {
        int fd = open(c->log_path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            mp_oserror(err, errno, c->log_path);
            return -1;
        }
        struct stat fst;
        if (fstat(fd, &fst) == 0 && (fst.st_dev != L->dev || fst.st_ino != L->ino)) {
            mp_log_reset(L, pid); /* replaced between stat() and open() */
            L->dev = fst.st_dev;
            L->ino = fst.st_ino;
            L->bound = 1;
        }
        for (;;) {
            ssize_t n = pread(fd, buf, sizeof buf, L->off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                int e = errno;
                close(fd);
                mp_oserror(err, e, NULL);
                return -1;
            }
            if (n == 0)
                break;
            mp_scan(L, buf, (size_t)n);
            L->off += n;
        }
        close(fd);
    }
    return mp_log_current(L, state, size);
}

/* ---- p2p_connected(): any /sys/class/net/p2p-* with operstate "up" -------------- */

static int mp_p2p_up(const mp_ctx *c)
{
    static char buf[8192] __attribute__((aligned(8)));
    int dfd = open(c->net, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return 0;
    int up = 0;
    ssize_t n;
    while (!up && (n = getdents64(dfd, buf, sizeof buf)) > 0) {
        for (ssize_t off = 0; off < n && !up;) {
            struct dirent64 *d = (struct dirent64 *)(void *)(buf + off);
            off += d->d_reclen;
            if (strncmp(d->d_name, "p2p-", 4) != 0)
                continue;
            char rel[300], text[64];
            if (snprintf(rel, sizeof rel, "%s/operstate", d->d_name) >= (int)sizeof rel)
                continue;
            int r = mp_read_text(dfd, rel, text, sizeof text, NULL);
            if (r < 0)
                continue;
            const char *s = text;
            size_t len = (size_t)r;
            mp_strip(&s, &len);
            up = len == 2 && memcmp(s, "up", 2) == 0;
        }
    }
    close(dfd);
    return up;
}

/* ---- brightness ------------------------------------------------------------------ */

static int mp_write_int(const mp_ctx *c, const char *path, long long v, mp_str *err)
{
    if (c->dry_run) {
        fprintf(c->out, "dry-run: would write %lld to %s\n", v, path);
        fflush(c->out);
        return 0;
    }
    char line[32];
    int len = snprintf(line, sizeof line, "%lld\n", v);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        mp_oserror(err, errno, path);
        return -1;
    }
    ssize_t w;
    do w = write(fd, line, (size_t)len); while (w < 0 && errno == EINTR);
    int e = w < 0 ? errno : 0;
    if (close(fd) < 0 && !e)
        e = errno;
    if (e) {
        mp_oserror(err, e, NULL);
        return -1;
    }
    return 0;
}

static long long mp_floordiv2(long long v)
{
    return v >= 0 ? v / 2 : -((-v + 1) / 2);
}

static int mp_dim(mp_ctx *c, mp_str *err)
{
    long long current, max, now;
    if (!mp_exists(c->saved)) {
        if (mp_read_int(c->brightness, 1, &current, err) < 0 ||
            mp_read_int(c->max_brightness, 0, &max, err) < 0 ||
            mp_write_int(c, c->saved, current ? current : mp_floordiv2(max), err) < 0)
            return -1;
    }
    if (mp_read_int(c->brightness, 1, &now, err) < 0)
        return -1;
    if (now != 0 && mp_write_int(c, c->brightness, 0, err) < 0)
        return -1;
    return 0;
}

static int mp_restore(mp_ctx *c, mp_str *err)
{
    long long target;
    if (!mp_exists(c->saved))
        return 0;
    if (mp_read_int(c->saved, 1, &target, err) < 0 ||
        mp_write_int(c, c->brightness, target, err) < 0)
        return -1;
    if (c->dry_run) {
        fprintf(c->out, "dry-run: would remove %s\n", c->saved);
        fflush(c->out);
        return 0;
    }
    if (unlink(c->saved) < 0) {
        mp_oserror(err, errno, c->saved);
        return -1;
    }
    return 0;
}

/* streaming = state == STREAMING and p2p and DIM_ENABLED.exists() (short-circuit). */
static int mp_evaluate(mp_ctx *c, long *pid, mp_str *err)
{
    char state[MP_STATE_MAX];
    *pid = mp_find_gnd(c);
    int r = mp_stream_state(c, *pid, state, sizeof state, err);
    if (r <= 0)
        return r;
    return strcmp(state, MP_STREAMING) == 0 && mp_p2p_up(c) && mp_exists(c->dim_flag);
}

/* ---- watch ---------------------------------------------------------------------- */

static volatile sig_atomic_t mp_signalled;

static void mp_on_signal(int sig)
{
    (void)sig;
    mp_signalled = 1;
}

static void mp_watch_setup(mp_ctx *c)
{
    if (c->ino_fd < 0)
        c->ino_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (c->ino_fd >= 0 && c->dir_wd < 0)
        c->dir_wd = inotify_add_watch(c->ino_fd, c->state_dir,
                                      IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE |
                                      IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR);
}

/* Read all queued events; 1 if screencast.log was written, created or moved in. */
static int mp_inotify_drain(mp_ctx *c)
{
    static char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    int hit = 0;
    for (;;) {
        ssize_t n = read(c->ino_fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return hit;
        for (char *p = buf; p < buf + n;) {
            struct inotify_event *e = (struct inotify_event *)(void *)p;
            p += sizeof *e + e->len;
            if (e->mask & IN_Q_OVERFLOW)
                hit = 1;
            if (e->wd < 0 || e->wd != c->dir_wd)
                continue;
            if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT | IN_IGNORED)) {
                if (!(e->mask & IN_IGNORED))
                    inotify_rm_watch(c->ino_fd, c->dir_wd);
                c->dir_wd = -1; /* re-armed (or 1 s polling) by the caller */
                continue;
            }
            if (e->len && strcmp(e->name, MP_LOG_NAME) == 0)
                hit = 1;
        }
    }
}

/* wait(): 1 if a stop signal arrived. timeout_ns < 0 waits for the log only. */
static int mp_wait(mp_ctx *c, int64_t timeout_ns, const sigset_t *mask)
{
    mp_watch_setup(c);
    if (c->ino_fd < 0 || c->dir_wd < 0)
        timeout_ns = MP_RECHECK_NS;
    int64_t deadline = timeout_ns >= 0 ? mp_now_ns() + timeout_ns : -1;
    for (;;) {
        struct timespec ts, *tsp = NULL;
        if (deadline >= 0) {
            int64_t left = deadline - mp_now_ns();
            if (left <= 0)
                return 0;
            ts.tv_sec = (time_t)(left / 1000000000LL);
            ts.tv_nsec = (long)(left % 1000000000LL);
            tsp = &ts;
        }
        struct pollfd p = { .fd = c->ino_fd, .events = POLLIN };
        nfds_t nfds = c->ino_fd >= 0 && c->dir_wd >= 0;
        int r = ppoll(&p, nfds, tsp, mask);
        if (mp_signalled)
            return 1;
        if (r < 0) {
            if (errno == EINTR)
                continue;
            close(c->ino_fd); /* unusable: fall back to 1 s polling */
            c->ino_fd = c->dir_wd = -1;
            return 0;
        }
        if (r == 0 || mp_inotify_drain(c) || c->dir_wd < 0)
            return 0;
    }
}

static int mp_cmd_watch(mp_ctx *c)
{
    sigset_t block, orig;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigprocmask(SIG_BLOCK, &block, &orig);
    sigdelset(&orig, SIGTERM);
    sigdelset(&orig, SIGINT);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = mp_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    mp_watch_setup(c); /* before the first check, like the Python log_watch() */

    static char err[1024], last[1024];
    for (;;) {
        mp_str e = { err, 0, sizeof err };
        err[0] = '\0';
        long pid = 0;
        int dim = mp_evaluate(c, &pid, &e);
        int failed = dim < 0 || (dim ? mp_dim(c, &e) : mp_restore(c, &e)) < 0;
        if (failed && strcmp(err, last) != 0) {
            fprintf(stderr, "claw-miracast-panel: %s\n", err);
            memcpy(last, err, sizeof last);
        } else if (!failed) {
            last[0] = '\0';
        }
        /* Every second while a cast session exists or the panel is dark;
         * otherwise until the screencast log is written (a cast starts). */
        int64_t timeout = failed || pid > 0 || mp_exists(c->saved) ? MP_RECHECK_NS : -1;
        if (mp_wait(c, timeout, &orig))
            break;
    }
    mp_str e = { err, 0, sizeof err };
    err[0] = '\0';
    if (mp_restore(c, &e) < 0) {
        fprintf(stderr, "claw-miracast-panel: %s\n", err);
        return 1;
    }
    return 0;
}

/* ---- status / restore -------------------------------------------------------------- */

static int mp_cmd_status(mp_ctx *c, FILE *out)
{
    char err[1024], state[MP_STATE_MAX], pidtext[24];
    mp_str e = { err, 0, sizeof err };
    err[0] = '\0';
    long pid = mp_find_gnd(c);
    int r = mp_stream_state(c, pid, state, sizeof state, &e);
    long long brightness;
    if (r >= 0) {
        int p2p = mp_p2p_up(c);
        int dim = mp_exists(c->dim_flag);
        if (mp_read_int(c->brightness, 1, &brightness, &e) == 0) {
            if (pid > 0)
                snprintf(pidtext, sizeof pidtext, "%ld", pid);
            else
                strcpy(pidtext, "None");
            fprintf(out, "pid=%s state=%s p2p=%s dim_enabled=%s brightness=%lld\n",
                    pidtext, r ? state : "None", p2p ? "True" : "False",
                    dim ? "True" : "False", brightness);
            return 0;
        }
    }
    fprintf(stderr, "claw-miracast-panel: %s\n", err);
    return 1;
}

static int mp_cmd_restore(mp_ctx *c)
{
    char err[1024];
    mp_str e = { err, 0, sizeof err };
    err[0] = '\0';
    if (mp_restore(c, &e) == 0)
        return 0;
    fprintf(stderr, "claw-miracast-panel: %s\n", err);
    return 1;
}

#ifdef CLAW_TEST
#define MP_MAIN mp_main
#else
#define MP_MAIN main
#endif

int MP_MAIN(int argc, char **argv)
{
    static mp_ctx ctx;
    if (mp_ctx_init(&ctx) < 0) {
        fputs("claw-miracast-panel: path override too long\n", stderr);
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "status") == 0)
        return mp_cmd_status(&ctx, stdout);
    if (argc == 2 && strcmp(argv[1], "watch") == 0) {
        static char outbuf[4096];
        setvbuf(stdout, outbuf, _IOLBF, sizeof outbuf);
        return mp_cmd_watch(&ctx);
    }
    if (argc == 2 && strcmp(argv[1], "restore") == 0)
        return mp_cmd_restore(&ctx);
    fputs("usage: claw-miracast-panel status|watch|restore\n", stderr);
    return 1;
}
