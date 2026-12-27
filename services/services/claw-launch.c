/* claw-launch: start one launcher request and observe it (C port of integration/launch.py).
 *
 *   claw-launch --command CMD [--workdir DIR] [--game] [--steam-app-id N] [--game-file F]
 *
 * CMD runs through /bin/sh -c in its own session and process group, with stdin, stdout and
 * stderr on /dev/null and no inherited descriptors.  Apps (and games that cannot be
 * attributed) are observed until the command exits; the first TERM/INT then stops the whole
 * group: TERM, up to 3 s of reaping while it drains, then KILL.  A game with a Steam app ID
 * or wrapper file is followed through its runtime processes instead, since a bare Steam URI
 * returns at once: processes of uid 1000 whose environment carries SteamAppId/SteamGameId,
 * or the gate admitted for the selected wrapper, tied to this launch by ancestry, session
 * or inherited token. Detached Steam-client-spawned runtimes are observed through Steam IPC
 * identity but are not owned by this request. Home (TERM/INT) stops the request group and signals
 * only owned runtimes pinned by (pid, start time) through pidfds; claw-home-reset closes detached
 * Steam IPC windows through Wayland toplevel management.
 *
 * Exit status: the command's status, 256-N when it was killed by signal N (Python's negative
 * return code), 128+signal after a cancellation, 1 when the command could not be started or
 * no runtime appeared within 180 s, 0/2 for --help and usage errors.
 *
 * Test hooks: CLAW_PROC_ROOT (default /proc) and CLAW_GAME_SESSION_PATH (the gate binary
 * recognised in command lines, default /home/claw/.local/bin/claw-game-session).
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
#include <sys/ioctl.h>
#include <sys/file.h>
#include "group-workers.h"
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define OWNER_UID 1000
#define DEFAULT_SESSION "/home/claw/.local/bin/claw-game-session"
#define DEFAULT_WORKDIR "/home/claw"
#define STARTUP_TIMEOUT 180.0
#define SET_CAP 512

struct identity { long long pid, start, parent, session; };
struct idset { size_t n; struct identity v[SET_CAP]; };

static int proc_fd = -1;
static const char *session_path = DEFAULT_SESSION;
static volatile sig_atomic_t got_sig;     /* first TERM/INT, like the Python `cancelled` list */
static sigset_t base_mask, cancel_mask;   /* inherited mask; inherited mask + TERM + INT */

static void on_cancel(int sig)
{
    if (!got_sig) got_sig = sig;
}

/* ---- time ---------------------------------------------------------------------------- */

static double now_mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static struct timespec span(double seconds)
{
    struct timespec t = {0, 0};
    if (seconds > 0) {
        t.tv_sec = (time_t)seconds;
        t.tv_nsec = (long)((seconds - (double)t.tv_sec) * 1e9);
        if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    }
    return t;
}

/* Sleep the whole interval (handlers only record signals). */
static void pause_for(double seconds)
{
    struct timespec end, d = span(seconds);
    clock_gettime(CLOCK_MONOTONIC, &end);
    end.tv_sec += d.tv_sec;
    end.tv_nsec += d.tv_nsec;
    if (end.tv_nsec >= 1000000000L) { end.tv_sec++; end.tv_nsec -= 1000000000L; }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &end, NULL) == EINTR) {}
}

/* Wait until fd is readable, the timeout passes (seconds < 0: none) or the first TERM/INT
 * arrives.  The signals stay blocked between the check and ppoll, which unblocks them
 * atomically, so a cancellation can never be missed. */
static void wait_event(int fd, double seconds)
{
    sigprocmask(SIG_SETMASK, &cancel_mask, NULL);
    if (!got_sig) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        struct timespec t = span(seconds);
        (void)ppoll(fd >= 0 ? &p : NULL, fd >= 0 ? 1 : 0, seconds < 0 ? NULL : &t, &base_mask);
    }
    sigprocmask(SIG_SETMASK, &base_mask, NULL);
}

/* ---- small parsers (Python str semantics on ASCII) ----------------------------------- */

static bool py_space(unsigned char c) { return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f); }
static bool py_break(unsigned char c) { return c == '\n' || c == '\r' || c == '\v' || c == '\f' || (c >= 0x1c && c <= 0x1e); }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static bool all_digits(const char *s)
{
    if (!*s) return false;
    for (; *s; s++) if (!is_digit(*s)) return false;
    return true;
}

static const char *canonical_app_id(const char *s)
{
    s += strspn(s, "0");
    return all_digits(s) ? s : NULL;
}

/* int(): optional sign, digits with single underscores between them. */
static bool py_int(const char *s, size_t n, long long *out)
{
    size_t i = 0;
    bool negative = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) negative = s[i++] == '-';
    if (i >= n || !is_digit(s[i])) return false;
    unsigned long long v = 0;
    for (; i < n; i++) {
        if (s[i] == '_' && i + 1 < n && is_digit(s[i + 1])) continue;
        if (!is_digit(s[i]) || v > (ULLONG_MAX - 9) / 10) return false;
        v = v * 10 + (unsigned)(s[i] - '0');
    }
    if (v > (unsigned long long)LLONG_MAX) return false;
    *out = negative ? -(long long)v : (long long)v;
    return true;
}

/* str.split()[k] */
static bool nth_token(const char *s, size_t n, int k, const char **tok, size_t *len)
{
    size_t i = 0;
    for (;;) {
        while (i < n && py_space((unsigned char)s[i])) i++;
        if (i >= n) return false;
        size_t start = i;
        while (i < n && !py_space((unsigned char)s[i])) i++;
        if (k-- == 0) { *tok = s + start; *len = i - start; return true; }
    }
}

/* Strict UTF-8 (Path.read_text); a sequence cut by a full buffer is accepted. */
static bool utf8_ok(const unsigned char *s, size_t n, bool truncated)
{
    for (size_t i = 0; i < n;) {
        unsigned c = s[i], len;
        if (c < 0x80) { i++; continue; }
        if (c >= 0xc2 && c <= 0xdf) len = 2;
        else if (c >= 0xe0 && c <= 0xef) len = 3;
        else if (c >= 0xf0 && c <= 0xf4) len = 4;
        else return false;
        for (unsigned k = 1; k < len; k++) {
            if (i + k >= n) return truncated;
            unsigned d = s[i + k];
            if ((d & 0xc0) != 0x80) return false;
            if (k == 1 && ((c == 0xe0 && d < 0xa0) || (c == 0xed && d > 0x9f) ||
                           (c == 0xf0 && d < 0x90) || (c == 0xf4 && d > 0x8f))) return false;
        }
        i += len;
    }
    return true;
}

/* ---- /proc ---------------------------------------------------------------------------- */

static ssize_t read_proc(const char *path, char *buf, size_t cap, bool *truncated)
{
    if (proc_fd < 0) return -1;
    int fd;
    do fd = openat(proc_fd, path, O_RDONLY | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    size_t n = 0;
    while (n < cap) {
        ssize_t r = read(fd, buf + n, cap - n);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { close(fd); return -1; }
        if (r == 0) break;
        n += (size_t)r;
    }
    close(fd);
    *truncated = n == cap;
    return (ssize_t)n;
}

/* Owned (real uid 1000), non-zombie process identity: (pid, start time in ticks). */
static bool read_identity_name(const char *name, struct identity *id, bool allow_zombie)
{
    char path[64], buf[4096];
    size_t name_len = strlen(name);
    bool cut;
    const char *tok;
    size_t tok_len;
    long long value;
    if (name_len == 0 || name_len > 40) return false;

    snprintf(path, sizeof path, "%s/status", name);
    ssize_t n = read_proc(path, buf, sizeof buf, &cut);
    if (n < 0 || !utf8_ok((unsigned char *)buf, (size_t)n, cut)) return false;
    const char *line = NULL;
    size_t line_len = 0;
    for (size_t i = 0; i < (size_t)n;) {
        size_t j = i;
        while (j < (size_t)n && !py_break((unsigned char)buf[j])) j++;
        if (j - i >= 4 && memcmp(buf + i, "Uid:", 4) == 0) { line = buf + i; line_len = j - i; break; }
        i = j + 1;
    }
    if (!line || !nth_token(line, line_len, 1, &tok, &tok_len) ||
        !py_int(tok, tok_len, &value) || value != OWNER_UID) return false;

    snprintf(path, sizeof path, "%s/stat", name);
    n = read_proc(path, buf, sizeof buf, &cut);
    if (n < 0 || !utf8_ok((unsigned char *)buf, (size_t)n, cut)) return false;
    const char *paren = memrchr(buf, ')', (size_t)n);
    const char *fields = paren ? paren + 1 : buf;
    size_t fields_len = (size_t)(buf + n - fields);
    if (!nth_token(fields, fields_len, 0, &tok, &tok_len) ||
        (!allow_zombie && tok_len == 1 && strchr("ZXx", tok[0]))) return false;
    if (!nth_token(fields, fields_len, 1, &tok, &tok_len) || !py_int(tok, tok_len, &id->parent)) return false;
    if (!nth_token(fields, fields_len, 3, &tok, &tok_len) || !py_int(tok, tok_len, &id->session)) return false;
    if (!nth_token(fields, fields_len, 19, &tok, &tok_len) || !py_int(tok, tok_len, &id->start)) return false;
    return py_int(name, name_len, &id->pid);
}

static bool read_identity(long long pid, struct identity *id)
{
    char name[24];
    snprintf(name, sizeof name, "%lld", pid);
    return read_identity_name(name, id, false);
}

static bool same_identity(const struct identity *a, const struct identity *b)
{
    return a->pid == b->pid && a->start == b->start;
}

static bool identity_alive(const struct identity *id)
{
    struct identity now;
    return read_identity(id->pid, &now) && same_identity(&now, id);
}

static bool set_has(const struct idset *s, const struct identity *id)
{
    for (size_t i = 0; i < s->n; i++) if (same_identity(&s->v[i], id)) return true;
    return false;
}

static bool set_add(struct idset *s, const struct identity *id)
{
    if (set_has(s, id)) return true;
    if (s->n == SET_CAP) return false;
    s->v[s->n++] = *id;
    return true;
}

/* cmdline split at NUL like bytes.split(b'\0'); the first ARGS_SEEN pieces are kept. */
#define ARGS_SEEN 5
struct cmdline {
    size_t count;
    const char *arg[ARGS_SEEN];
    size_t len[ARGS_SEEN];
    bool whole[ARGS_SEEN];
};
static char cmd_buf[32768];

static bool read_cmdline(const char *name, struct cmdline *c)
{
    char path[64];
    bool cut;
    snprintf(path, sizeof path, "%s/cmdline", name);
    ssize_t n = read_proc(path, cmd_buf, sizeof cmd_buf, &cut);
    if (n < 0) return false;
    memset(c, 0, sizeof *c);
    c->count = 1;
    size_t k = 0;
    const char *p = cmd_buf, *end = cmd_buf + n, *nul;
    while ((nul = memchr(p, 0, (size_t)(end - p)))) {
        if (k < ARGS_SEEN) { c->arg[k] = p; c->len[k] = (size_t)(nul - p); c->whole[k++] = true; }
        c->count++;
        p = nul + 1;
    }
    if (k < ARGS_SEEN) { c->arg[k] = p; c->len[k] = (size_t)(end - p); c->whole[k] = !cut; }
    return true;
}

static bool arg_is(const struct cmdline *c, size_t i, const char *s)
{
    size_t n = strlen(s);
    return i < c->count && i < ARGS_SEEN && c->arg[i] && c->whole[i] &&
           c->len[i] == n && memcmp(c->arg[i], s, n) == 0;
}

/* Path(argv[0]).name: last component that is neither empty nor '.'. */
static bool exe_in(const struct cmdline *c, const char *const *names)
{
    if (!c->arg[0] || !c->whole[0]) return false;
    const char *s = c->arg[0];
    size_t end = c->len[0];
    while (end > 0) {
        size_t start = end;
        while (start > 0 && s[start - 1] != '/') start--;
        size_t len = end - start;
        if (len && !(len == 1 && s[start] == '.')) {
            for (; *names; names++)
                if (strlen(*names) == len && memcmp(*names, s + start, len) == 0) return true;
            return false;
        }
        if (start == 0) break;
        end = start - 1;
    }
    return false;
}

static const char *const steam_helpers[] = {"steam", "steam.sh", "steamwebhelper", "gameoverlayui",
                                            "steamerrorreporter", "steamservice", "crashpad_handler", NULL};

/* Exact environment entry under either key, streamed through a fixed buffer; values
 * are compared in place.  1 match, 0 absent, -1 unreadable or conflicting Steam ID. */
static char env_buf[16384];

static int environ_matches(const char *name, const char *key_a, const char *key_b, const char *value)
{
    const size_t ka = strlen(key_a), kb = key_b ? strlen(key_b) : 0, id_len = strlen(value);
    char path[64];
    snprintf(path, sizeof path, "%s/environ", name);
    int fd;
    do fd = openat(proc_fd, path, O_RDONLY | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    size_t pos = 0;
    bool a = true, b = key_b != NULL, steam_key = false;
    int found = 0;
    for (;;) {
        ssize_t r = read(fd, env_buf, sizeof env_buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { found = -1; break; }
        for (ssize_t i = 0; i < (r ? r : 1); i++) {
            char ch = r ? env_buf[i] : 0;
            if (ch == 0) {
                if ((a && pos == ka + id_len) || (b && pos == kb + id_len)) found = 1;
                else if (steam_key) { found = -1; goto done; }
                if (!r || (found && !key_b)) goto done;
                steam_key = false;
                pos = 0;
                a = true;
                b = key_b != NULL;
                continue;
            }
            if (!a && !b) {   /* skip the rest of this entry */
                const char *nul = memchr(env_buf + i, 0, (size_t)(r - i));
                if (!nul) break;
                i = nul - env_buf - 1;
                continue;
            }
            /* Only the two Steam ID keys accept zero padding. */
            if (key_b && ch == '0' && ((a && pos == ka) || (b && pos == kb))) continue;
            if (a && (pos >= ka + id_len || ch != (pos < ka ? key_a[pos] : value[pos - ka]))) a = false;
            if (b && (pos >= kb + id_len || ch != (pos < kb ? key_b[pos] : value[pos - kb]))) b = false;
            pos++;
            if (key_b && ((a && pos == ka) || (b && pos == kb))) steam_key = true;
        }
    }
done:
    close(fd);
    return found;
}

/* os.path.realpath(path) of Python 3.14 (non-strict): symlinks resolved component by
 * component, missing parts and symlink loops kept literally.  Fixed buffers; false only
 * when they overflow. */
static const char *wrapper_workdir = DEFAULT_WORKDIR;
static bool py_realpath(const char *in, size_t in_len, const char *base, char *out, size_t cap)
{
    enum { POOL = 16384, ITEMS = 256, SEEN = 64 };
    static char pool[POOL];
    struct item { const char *s; size_t n; bool mark; } rest[ITEMS];
    struct seen { const char *path; size_t n; const char *real; size_t real_n; bool done; } seen[SEEN];
    size_t used = 0, nrest = 0, parts = 0, nseen = 0, len;
    char newpath[PATH_MAX * 2], target[PATH_MAX];

    bool relative = !in_len || in[0] != '/';
    if ((relative ? base[0] : in[0]) == '/') { out[0] = '/'; len = 1; }
    else {
        if (!getcwd(out, cap)) return false;
        len = strlen(out);
    }
#define PUSH_SPLIT(text, text_len) do {                                                      \
        const char *t_ = (text); size_t tl_ = (text_len), cnt_ = 1;                           \
        for (size_t q_ = 0; q_ < tl_; q_++) cnt_ += t_[q_] == '/';                            \
        if (nrest + cnt_ > ITEMS) return false;                                              \
        size_t e_ = tl_;                                                                     \
        for (size_t c_ = 0; c_ < cnt_; c_++) {                                               \
            size_t s_ = e_;                                                                  \
            while (s_ > 0 && t_[s_ - 1] != '/') s_--;                                        \
            rest[nrest++] = (struct item){t_ + s_, e_ - s_, false};                          \
            e_ = s_ ? s_ - 1 : 0;                                                            \
        }                                                                                    \
        parts += cnt_;                                                                       \
    } while (0)
    PUSH_SPLIT(in, in_len);
    if (relative) PUSH_SPLIT(base, strlen(base));
    while (parts) {
        struct item it = rest[--nrest];
        if (it.mark) {   /* a symlink target is resolved: remember it */
            struct item link = rest[--nrest];
            for (size_t i = 0; i < nseen; i++)
                if (seen[i].n == link.n && memcmp(seen[i].path, link.s, link.n) == 0) {
                    if (used + len > POOL) return false;
                    memcpy(pool + used, out, len);
                    seen[i] = (struct seen){seen[i].path, seen[i].n, pool + used, len, true};
                    used += len;
                }
            continue;
        }
        parts--;
        if (!it.n || (it.n == 1 && it.s[0] == '.')) continue;
        if (it.n == 2 && it.s[0] == '.' && it.s[1] == '.') {
            const char *slash = memrchr(out, '/', len);
            len = slash && slash > out ? (size_t)(slash - out) : 1;
            continue;
        }
        size_t np = len;
        if (np + it.n + 2 > sizeof newpath || np + it.n + 2 > cap) return false;
        memcpy(newpath, out, len);
        if (!(len == 1 && out[0] == '/')) newpath[np++] = '/';
        memcpy(newpath + np, it.s, it.n);
        np += it.n;
        newpath[np] = 0;
        struct stat st;
        size_t hit = SIZE_MAX;
        ssize_t tl = -1;
        if (lstat(newpath, &st) == 0 && S_ISLNK(st.st_mode)) {
            for (size_t i = 0; i < nseen && hit == SIZE_MAX; i++)
                if (seen[i].n == np && memcmp(seen[i].path, newpath, np) == 0) hit = i;
            if (hit != SIZE_MAX && seen[hit].done) {   /* already resolved */
                memcpy(out, seen[hit].real, seen[hit].real_n);
                len = seen[hit].real_n;
                continue;
            }
            if (hit == SIZE_MAX) tl = readlink(newpath, target, sizeof target);
        }
        if (tl <= 0 || (size_t)tl >= sizeof target) {
            memcpy(out, newpath, np);   /* plain component, missing part, error or loop */
            len = np;
            continue;
        }
        if (target[0] == '/') { out[0] = '/'; len = 1; }
        if (nseen == SEEN || used + np + (size_t)tl > POOL || nrest + 2 > ITEMS) return false;
        char *link = pool + used;
        memcpy(link, newpath, np);
        used += np;
        seen[nseen++] = (struct seen){link, np, NULL, 0, false};
        rest[nrest++] = (struct item){link, np, false};
        rest[nrest++] = (struct item){NULL, 0, true};
        char *copy = pool + used;
        memcpy(copy, target, (size_t)tl);
        used += (size_t)tl;
        PUSH_SPLIT(copy, (size_t)tl);
    }
#undef PUSH_SPLIT
    if (len >= cap) return false;
    out[len] = 0;
    return true;
}

/* An installed admission gate: claw-game-session -- WRAPPER --claw-gate-admitted ...  The C
 * binary is argv[0]; the Python original ran as `python3 claw-game-session`, argv[1]. */
static bool is_supervisor(const struct cmdline *c, long long pid, const char *game_file, const char *selected)
{
    for (size_t o = 0; o <= 1; o++) {
        if (c->count < o + 2 || !arg_is(c, o, session_path) || !arg_is(c, o + 1, "--")) continue;
        if (!game_file) return true;
        if (c->count < o + 4 || !arg_is(c, o + 3, "--claw-gate-admitted") || !c->whole[o + 2]) return false;
        const char *script = c->arg[o + 2], *base = wrapper_workdir;
        size_t len = c->len[o + 2];
        char real[PATH_MAX * 2], cwd[PATH_MAX], path[32];
        if (!len) return false;
        if (script[0] != '/') {
            snprintf(path, sizeof path, "%lld/cwd", pid);
            ssize_t n = readlinkat(proc_fd, path, cwd, sizeof cwd);
            if (n == sizeof cwd) return false;
            if (n > 0) { cwd[n] = 0; base = cwd; }
        } else if (len == strlen(game_file) && !memcmp(script, game_file, len)) return true;
        return selected && py_realpath(script, len, base, real, sizeof real) && !strcmp(real, selected);
    }
    return false;
}

struct dent64 { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; };
static _Alignas(8) char dent_buf[32768];

static bool allowed_child(const char *name, const char *app_id)
{
    if (!app_id) return true;
    struct cmdline c;
    return read_cmdline(name, &c) && !exe_in(&c, steam_helpers) &&
           environ_matches(name, "SteamAppId=", "SteamGameId=", app_id) >= 0;
}

enum { SUP_NONE, SUP_ALL, SUP_GATES };

/* One pass over the process table.  runtimes: owned processes whose environment names
 * app_id (Steam client helpers excluded); supervisors: admission gates (SUP_ALL), optionally
 * scoped to one wrapper, or only those that are also runtimes (SUP_GATES). */
static void proc_scan(const char *app_id, int sup, const char *game_file, const char *selected,
                      const struct idset *baseline, struct idset *runtimes, struct idset *supervisors)
{
    if (runtimes) runtimes->n = 0;
    if (supervisors) supervisors->n = 0;
    if (app_id) app_id = canonical_app_id(app_id);
    if ((!app_id && sup != SUP_ALL) || proc_fd < 0 || lseek(proc_fd, 0, SEEK_SET) < 0) return;
    for (;;) {
        long n = syscall(SYS_getdents64, proc_fd, dent_buf, sizeof dent_buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        for (long off = 0; off < n;) {
            const struct dent64 *d = (const struct dent64 *)(dent_buf + off);
            off += d->reclen;
            struct identity id, again;
            struct cmdline c;
            if (!all_digits(d->name) || !read_identity_name(d->name, &id, false) ||
                (baseline && set_has(baseline, &id)) || !read_cmdline(d->name, &c)) continue;
            bool gate = (sup == SUP_ALL || sup == SUP_GATES) && is_supervisor(&c, id.pid, game_file, selected);
            int match = app_id ? environ_matches(d->name, "SteamAppId=", "SteamGameId=", app_id) : 0;
            bool runtime = app_id && match == 1 && !exe_in(&c, steam_helpers);
            gate = gate && (sup != SUP_GATES || runtime);
            if ((runtime || gate) && read_identity(id.pid, &again) && same_identity(&id, &again)) {
                if (runtime && runtimes) set_add(runtimes, &id);
                if (gate && supervisors) set_add(supervisors, &id);
            }
        }
    }
}

struct scanner {
    const char *app_id, *game_file, *selected;
    const struct idset *baseline;
    const struct identity *request;
    char token[33];
};

/* Only a session led by an owned process is evidence. Steam itself can host many games. */
static bool matches_root(const struct identity *id, const struct identity *ref, bool request)
{
    if (same_identity(id, ref)) return true;
    if (ref->session != ref->pid || id->session != ref->pid || id->start < ref->start) return false;
    /* Only the direct child is held unreaped with WNOWAIT. */
    if (!request) return identity_alive(ref);
    char name[24];
    struct identity leader;
    snprintf(name, sizeof name, "%lld", ref->pid);
    return read_identity_name(name, &leader, true) && same_identity(&leader, ref);
}

static bool belongs_to(struct identity id, const struct identity *request, const struct idset *roots, const bool *owned)
{
    for (size_t depth = 0; depth < SET_CAP; depth++) {
        if (request && matches_root(&id, request, true)) return true;
        for (size_t i = 0; i < roots->n; i++)
            if (owned[i] && matches_root(&id, &roots->v[i], false)) return true;
        if (id.parent <= 1 || !read_identity(id.parent, &id)) break;
    }
    return false;
}

static bool steam_descendant(struct identity id)
{
    static const char *const clients[] = {"steam", "steamwebhelper", "reaper", NULL};
    for (size_t depth = 0; depth < SET_CAP && id.parent > 1; depth++) {
        struct identity parent;
        struct cmdline c;
        char name[24];
        if (!read_identity(id.parent, &parent) || parent.start > id.start) break;
        snprintf(name, sizeof name, "%lld", parent.pid);
        if (read_cmdline(name, &c) && exe_in(&c, clients) && identity_alive(&parent)) return true;
        id = parent;
    }
    return false;
}

static bool runtime_owned(const struct scanner *s, const struct identity *id, const struct idset *tracked, const bool *owned)
{
    char name[24];
    snprintf(name, sizeof name, "%lld", id->pid);
    return belongs_to(*id, s->request, tracked, owned) ||
           (*s->token && environ_matches(name, "CLAW_LAUNCH_TOKEN=", NULL, s->token) == 1);
}

/* runtime_scanner(): Steam gates or runtimes, the selected wrapper's gate, or nothing. */
static void scanner_scan(const struct scanner *s, struct idset *out, const struct idset *tracked, const bool *owned)
{
    out->n = 0;
    bool gate = s->game_file && *s->game_file;
    proc_scan(s->app_id, gate ? SUP_ALL : SUP_NONE, s->game_file, s->selected,
              s->baseline, out, gate ? out : NULL);
    if (!tracked) return;  /* baseline */
    size_t kept = 0;
    for (size_t i = 0; i < out->n; i++) {
        const struct identity *id = &out->v[i];
        if ((runtime_owned(s, id, tracked, owned) && identity_alive(id)) || (s->app_id && s->request && id->start >= s->request->start &&
                      steam_descendant(*id) && identity_alive(id)))
            out->v[kept++] = *id;
    }
    out->n = kept;
}

/* ---- signalling ------------------------------------------------------------------------ */

static int pidfd_of(long long pid)
{
    if (pid <= 0 || pid > INT_MAX) { errno = ESRCH; return -1; }
    return (int)syscall(SYS_pidfd_open, (pid_t)pid, 0);
}

/* Pin then recheck the owned runtime; never signal a reused numerical PID.  Returns the
 * pidfd that carried the signal, or -1. */
static int pinned_signal(const struct identity *id, int sig)
{
    int fd = pidfd_of(id->pid);
    if (fd < 0) return -1;
    if (identity_alive(id) && syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0) == 0) return fd;
    close(fd);
    return -1;
}

struct request { pid_t pid; int pidfd; bool done; int status; bool stopping_group; };

/* Keep the leader waitable until the last possible group signal. */
static bool request_poll(struct request *r)
{
    if (r->done) return true;
    if (r->pidfd >= 0) {
        struct pollfd p = {.fd = r->pidfd, .events = POLLIN};
        if (poll(&p, 1, 0) <= 0 || !(p.revents & POLLIN)) return false;
    }
    siginfo_t si;
    int rc;
    memset(&si, 0, sizeof si);
    do rc = waitid(P_PID, (id_t)r->pid, &si, WEXITED | WNOHANG | WNOWAIT); while (rc < 0 && errno == EINTR);
    if (rc < 0 || si.si_pid == 0) return false;
    r->done = true;
    r->status = si.si_code == CLD_EXITED ? si.si_status : -si.si_status;
    return true;
}

/* End an app's whole group and wait, so a quick relaunch finds e.g. Firefox's profile free. */
static void stop_group(struct request *r)
{
    pid_t group = r->pid;
    if (group <= 1) return;
    r->stopping_group = true;
    (void)killpg(group, SIGTERM);
    double deadline = now_mono() + 5.0;
    while (now_mono() < deadline) {
        if (request_poll(r) && !group_has_workers(group)) return;
        pause_for(.05);
    }
    (void)killpg(group, SIGKILL);
    deadline = now_mono() + 2.0;
    while (now_mono() < deadline) {
        if (request_poll(r) && !group_has_workers(group)) return;
        pause_for(.025);
    }
}

/* ---- game observation (observe_game) ---------------------------------------------------- */

struct observer {
    void *ctx;
    const char *app_id;
    void (*scan)(void *ctx, struct idset *out, const struct idset *tracked, const bool *owned);
    bool (*alive)(void *ctx, const struct identity *id);
    bool (*is_owned)(void *ctx, const struct identity *id, const struct idset *tracked, const bool *owned);
    bool (*stop)(void *ctx, const struct identity *id, int sig);
    void (*cancel_request)(void *ctx, int sig, bool before_runtime);
    bool (*poll_request)(void *ctx, int *status);
    double (*now)(void *ctx);
    void (*sleep)(void *ctx, double seconds);
    int (*cancelled)(void *ctx);
    double startup_timeout;
    bool owned[SET_CAP];
    bool cancelling;
};

/* Attributions only grow; when the set is full, identities that ended make room. */
static void track(struct observer *o, struct idset *tracked, const struct identity *id)
{
    for (size_t i = 0; i < tracked->n; i++) {
        if (!same_identity(&tracked->v[i], id)) continue;
        if (!o->owned[i]) o->owned[i] = o->is_owned(o->ctx, id, tracked, o->owned);
        return;
    }
    bool owned = o->is_owned(o->ctx, id, tracked, o->owned);
    if (o->cancelling && !owned) return;
    if (tracked->n == SET_CAP) {
        size_t kept = 0;
        for (size_t i = 0; i < tracked->n; i++)
            if (o->alive(o->ctx, &tracked->v[i])) {
                tracked->v[kept] = tracked->v[i];
                o->owned[kept++] = o->owned[i];
            }
        tracked->n = kept;
    }
    if (tracked->n < SET_CAP) {
        tracked->v[tracked->n] = *id;
        o->owned[tracked->n] = owned;
        tracked->n++;
    }
}

/* A wrapper's child need not carry a Steam app ID. Walk newly added children too. */
static void track_children(struct observer *o, struct idset *tracked, const struct idset *baseline)
{
    for (size_t i = 0; i < tracked->n; i++) {
        struct identity parent = tracked->v[i];
        char path[80], buf[SET_CAP * 12 + 1], *save;
        bool cut;
        snprintf(path, sizeof path, "%lld/task", parent.pid);
        int fd = openat(proc_fd, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) continue;
        DIR *tasks = fdopendir(fd);
        if (!tasks) { close(fd); continue; }
        struct dirent *entry;
        while ((entry = readdir(tasks))) {
            if (!all_digits(entry->d_name) || strlen(entry->d_name) > 10) continue;
            snprintf(path, sizeof path, "%lld/task/%.10s/children", parent.pid, entry->d_name);
            ssize_t n = read_proc(path, buf, sizeof buf - 1, &cut);
            if (n <= 0) continue;
            buf[n] = 0;
            for (char *name = strtok_r(buf, " ", &save); name; name = strtok_r(NULL, " ", &save)) {
                struct identity child;
                if (read_identity_name(name, &child, false) && child.parent == parent.pid &&
                    o->alive(o->ctx, &parent) && !set_has(baseline, &child) && allowed_child(name, o->app_id))
                    track(o, tracked, &child);
            }
        }
        closedir(tasks);
    }
}

static int observe_game(struct observer *o, const struct idset *baseline)
{
    struct idset tracked = {0}, current, forwarded = {0};
    double deadline = o->now(o->ctx) + o->startup_timeout;
    int sig, status;
    while (!tracked.n) {
        if (o->cancelled(o->ctx)) break;
        o->scan(o->ctx, &current, &tracked, o->owned);
        if (o->cancelled(o->ctx)) break;
        for (size_t i = 0; i < current.n; i++)
            if (!set_has(baseline, &current.v[i])) track(o, &tracked, &current.v[i]);
        if (tracked.n) {
            track_children(o, &tracked, baseline);
            break;
        }
        if (o->cancelled(o->ctx)) break;
        if (o->poll_request(o->ctx, &status) && status != 0) {
            o->cancel_request(o->ctx, SIGTERM, true);
            return status;
        }
        if (o->now(o->ctx) >= deadline) {
            o->cancel_request(o->ctx, SIGTERM, true);
            return 1;
        }
        o->sleep(o->ctx, .25);
    }
    bool request_cancelled = false, killed = false, deferred_group = false;
    for (;;) {
        if ((sig = o->cancelled(o->ctx))) {
            o->cancelling = true;
            if (!killed) {
                o->scan(o->ctx, &current, &tracked, o->owned);
                for (size_t i = 0; i < current.n; i++)
                    if (!set_has(baseline, &current.v[i])) track(o, &tracked, &current.v[i]);
                track_children(o, &tracked, baseline);
            }
            if (!request_cancelled) {
                deadline = o->now(o->ctx) + 5.0;
                deferred_group = tracked.n != 0;
                o->cancel_request(o->ctx, sig, !deferred_group);
                request_cancelled = true;
                continue;
            }
            bool escalate = o->now(o->ctx) >= deadline;
            bool running = deferred_group && !o->poll_request(o->ctx, &status);
            /* Signal newly discovered children before their admission wrapper. */
            for (size_t i = tracked.n; i-- > 0;) {
                if (!o->owned[i] || !o->alive(o->ctx, &tracked.v[i])) continue;
                running = true;
                if (killed) continue;
                if (escalate) o->stop(o->ctx, &tracked.v[i], SIGKILL);
                else if (!set_has(&forwarded, &tracked.v[i]) && o->stop(o->ctx, &tracked.v[i], sig))
                    set_add(&forwarded, &tracked.v[i]);
            }
            if (!running || (killed && escalate)) return 128 + sig;
            if (escalate) {
                if (deferred_group) o->cancel_request(o->ctx, SIGKILL, false);
                killed = true;
                deadline = o->now(o->ctx) + 1.0;
            }
            o->sleep(o->ctx, .1);
            continue;
        }
        o->scan(o->ctx, &current, &tracked, o->owned);
        if (o->cancelled(o->ctx)) continue;
        for (size_t i = 0; i < current.n; i++)
            if (!set_has(baseline, &current.v[i])) track(o, &tracked, &current.v[i]);
        track_children(o, &tracked, baseline);
        if (o->cancelled(o->ctx)) continue;
        bool running = false;
        for (size_t i = 0; i < tracked.n && !running; i++)
            running = o->alive(o->ctx, &tracked.v[i]);
        if (!running) return o->poll_request(o->ctx, &status) ? status : 0;
        o->sleep(o->ctx, .5);
    }
}

#define PINNED_MAX 16
struct live {
    struct scanner scanner;
    struct request *request;
    bool has_identity;
    struct identity identity;
    int pinned[PINNED_MAX];   /* pidfds of signalled runtimes, to wake when they exit */
    size_t npinned;
};

static void live_scan(void *c, struct idset *out, const struct idset *tracked, const bool *owned)
{
    struct scanner *s = &((struct live *)c)->scanner;
    if (!got_sig) {
        scanner_scan(s, out, tracked, owned);
        return;
    }
    /* A detached child may have neither the wrapper argv nor a Steam ID. */
    out->n = 0;
    if (proc_fd < 0) return;
    int fd = openat(proc_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return; }
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        struct identity id;
        if (all_digits(entry->d_name) && read_identity_name(entry->d_name, &id, false) &&
            !set_has(s->baseline, &id) && !set_has(tracked, &id) &&
            allowed_child(entry->d_name, s->app_id) &&
            runtime_owned(s, &id, tracked, owned) && identity_alive(&id))
            set_add(out, &id);
    }
    closedir(dir);
}
static bool live_owned(void *c, const struct identity *id, const struct idset *tracked, const bool *owned)
{
    return runtime_owned(&((struct live *)c)->scanner, id, tracked, owned);
}
static bool live_alive(void *c, const struct identity *id) { (void)c; return identity_alive(id); }
static bool live_stop(void *c, const struct identity *id, int sig)
{
    struct live *l = c;
    int fd = pinned_signal(id, sig);
    if (fd < 0) return false;
    if (l->npinned < PINNED_MAX) l->pinned[l->npinned++] = fd;
    else close(fd);
    return true;
}
static void live_cancel(void *c, int sig, bool before_runtime)
{
    struct live *l = c;
    if (before_runtime) stop_group(l->request);
    else if (l->request->pid > 1) {
        l->request->stopping_group = true;
        (void)killpg(l->request->pid, sig);
    }
}
static bool live_poll(void *c, int *status)
{
    struct live *l = c;
    if (!request_poll(l->request)) return false;
    if (l->request->stopping_group && group_has_workers(l->request->pid)) return false;
    *status = l->request->status;
    return true;
}
static double live_now(void *c) { (void)c; return now_mono(); }
static void live_sleep(void *c, double seconds)
{
    struct live *l = c;
    if (!got_sig) { wait_event(-1, seconds); return; }   /* Home wakes the observer at once */
    if (!l->npinned) { pause_for(seconds); return; }
    /* Cancelling: keep the 0.1 s re-check, but wake as soon as a signalled runtime exits. */
    struct pollfd p[PINNED_MAX];
    struct timespec t = span(seconds);
    for (size_t i = 0; i < l->npinned; i++) p[i] = (struct pollfd){.fd = l->pinned[i], .events = POLLIN};
    (void)ppoll(p, l->npinned, &t, NULL);
    size_t kept = 0;
    for (size_t i = 0; i < l->npinned; i++) {
        if (p[i].revents) close(p[i].fd);
        else l->pinned[kept++] = p[i].fd;
    }
    l->npinned = kept;
}
static int live_cancelled(void *c) { (void)c; return got_sig; }

/* ---- command line (argparse emulation, Python 3.14 messages) -------------------------- */

enum { A_HELP, A_COMMAND, A_WORKDIR, A_GAME, A_STEAM, A_FILE, A_COUNT };
static const char *const opt_str[] = {"-h", "--help", "--command", "--workdir", "--game", "--steam-app-id", "--game-file"};
static const int opt_act[] = {A_HELP, A_HELP, A_COMMAND, A_WORKDIR, A_GAME, A_STEAM, A_FILE};
#define NOPT (sizeof opt_str / sizeof *opt_str)
static const char *const act_name[] = {"-h/--help", "--command", "--workdir", "--game", "--steam-app-id", "--game-file"};
static const bool act_value[] = {false, true, true, false, true, true};
static const char *const usage_parts[] = {"[-h]", "--command COMMAND", "[--workdir WORKDIR]", "[--game]",
                                          "[--steam-app-id STEAM_APP_ID]", "[--game-file GAME_FILE]"};
static const char *const help_invocation[] = {"-h, --help", "--command COMMAND", "--workdir WORKDIR", "--game",
                                              "--steam-app-id STEAM_APP_ID", "--game-file GAME_FILE"};

struct options { const char *value[A_COUNT]; bool game, have_command; };
static const char *prog = "";

struct text { char s[16384]; size_t n; };

static void put(struct text *t, const char *s, size_t n)
{
    if (n > sizeof t->s - t->n) n = sizeof t->s - t->n;
    memcpy(t->s + t->n, s, n);
    t->n += n;
}
static void puts_(struct text *t, const char *s) { put(t, s, strlen(s)); }
static void spaces(struct text *t, long n) { while (n-- > 0) put(t, " ", 1); }

static void write_all(int fd, const char *s, size_t n)
{
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
}

static bool printable(uint32_t c)
{
    return !(c < 0x20 || (c >= 0x7f && c <= 0xa0) || c == 0xad || (c >= 0xd800 && c <= 0xdfff) ||
             c == 0x1680 || (c >= 0x2000 && c <= 0x200f) || (c >= 0x2028 && c <= 0x202f) ||
             (c >= 0x205f && c <= 0x2064) || c == 0x3000 || (c >= 0xe000 && c <= 0xf8ff) ||
             c == 0xfeff || (c >= 0xfff9 && c <= 0xfffb) || c >= 0xf0000);
}

/* repr() of a str decoded from argv bytes (surrogateescape). */
static void put_repr(struct text *t, const char *s)
{
    char q = strchr(s, '\'') && !strchr(s, '"') ? '"' : '\'', esc[16];
    put(t, &q, 1);
    for (const unsigned char *p = (const unsigned char *)s; *p;) {
        uint32_t c = *p;
        size_t len = 1;
        if (c >= 0x80) {
            len = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
            bool ok = len && utf8_ok(p, len, false) && strnlen((const char *)p, len) == len;
            if (ok) {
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

/* shutil.get_terminal_size().columns - 2 */
static long help_width(void)
{
    long columns = 0;
    const char *env = getenv("COLUMNS");
    if (env) {
        size_t a = 0, b = strlen(env);
        long long v;
        while (a < b && py_space((unsigned char)env[a])) a++;
        while (b > a && py_space((unsigned char)env[b - 1])) b--;
        if (py_int(env + a, b - a, &v)) columns = v > 100000 ? 100000 : v < -100000 ? -100000 : (long)v;
    }
    if (columns <= 0) {
        struct winsize ws;
        columns = ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col ? ws.ws_col : 80;
    }
    return columns - 2;
}

/* HelpFormatter._format_usage(), including its get_lines() wrapping. */
static void put_usage(struct text *t, long width)
{
    const size_t nparts = sizeof usage_parts / sizeof *usage_parts;
    size_t prog_len = strlen(prog), full = prog_len;
    for (size_t i = 0; i < nparts; i++) full += (full ? 1 : 0) + strlen(usage_parts[i]);
    puts_(t, "usage: ");
    if ((long)(7 + full) <= width) {
        puts_(t, prog);
        for (size_t i = 0; i < nparts; i++) { if (i || prog_len) put(t, " ", 1); puts_(t, usage_parts[i]); }
        put(t, "\n", 1);
        return;
    }
    bool short_prog = 4 * (long)(7 + prog_len) <= 3 * width;
    long indent = short_prog ? (long)(7 + prog_len + 1) : 7;
    /* Short prog: prog and the parts share the first line.  Long prog: prog alone first. */
    long line_len = short_prog ? 6 + (long)prog_len + 1 : indent - 1;
    bool in_line = short_prog;
    puts_(t, prog);
    for (size_t i = 0; i < nparts; i++) {
        long len = (long)strlen(usage_parts[i]);
        if (in_line && line_len + 1 + len > width) { in_line = false; line_len = indent - 1; }
        if (in_line) put(t, " ", 1);
        else { put(t, "\n", 1); spaces(t, indent); in_line = true; }
        puts_(t, usage_parts[i]);
        line_len += len + 1;
    }
    put(t, "\n", 1);
}

static void print_help(void)
{
    struct text t = {.n = 0};
    long width = help_width();
    put_usage(&t, width);
    puts_(&t, "\noptions:\n");
    long max_pos = width - 20 > 4 ? width - 20 : 4;
    if (max_pos > 24) max_pos = 24;
    long pos = 31 < max_pos ? 31 : max_pos, wrap = width - pos > 11 ? width - pos : 11, action_width = pos - 4;
    long first_indent;
    if ((long)strlen(help_invocation[0]) <= action_width) {
        spaces(&t, 2);
        puts_(&t, help_invocation[0]);
        spaces(&t, action_width - (long)strlen(help_invocation[0]) + 2);
        first_indent = 0;
    } else {
        puts_(&t, "  ");
        puts_(&t, help_invocation[0]);
        put(&t, "\n", 1);
        first_indent = pos;
    }
    static const char *const words[] = {"show", "this", "help", "message", "and", "exit"};
    long line = -1;
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) {
        long len = (long)strlen(words[i]);
        if (line >= 0 && line + 1 + len <= wrap) { put(&t, " ", 1); line += 1 + len; }
        else {
            if (line >= 0) { put(&t, "\n", 1); spaces(&t, pos); }
            else spaces(&t, first_indent);
            line = len;
        }
        puts_(&t, words[i]);
    }
    put(&t, "\n", 1);
    for (int a = A_COMMAND; a < A_COUNT; a++) { puts_(&t, "  "); puts_(&t, help_invocation[a]); put(&t, "\n", 1); }
    write_all(STDOUT_FILENO, t.s, t.n);
    exit(0);
}

static _Noreturn void usage_error(const struct text *message)
{
    struct text t = {.n = 0};
    put_usage(&t, help_width());
    puts_(&t, prog);
    puts_(&t, ": error: ");
    put(&t, message->s, message->n);
    put(&t, "\n", 1);
    write_all(STDERR_FILENO, t.s, t.n);
    exit(2);
}

static _Noreturn void argument_error(int action, const char *what, const char *explicit_arg)
{
    struct text m = {.n = 0};
    if (action >= 0) { puts_(&m, "argument "); puts_(&m, act_name[action]); puts_(&m, ": "); }
    puts_(&m, what);
    if (explicit_arg) put_repr(&m, explicit_arg);
    usage_error(&m);
}

struct match { int act; const char *os; bool eq; const char *explicit_arg; };

static int find_opt(const char *s, size_t n)
{
    for (size_t i = 0; i < NOPT; i++) if (strlen(opt_str[i]) == n && memcmp(opt_str[i], s, n) == 0) return (int)i;
    return -1;
}

/* _parse_optional(): false for a positional.  An ambiguous abbreviation is an optional; it
 * fails (consume_optional) only when parsing reaches it, so `consume` reports it. */
static bool classify(const char *arg, struct match *m, bool consume)
{
    size_t n = strlen(arg);
    int k;
    if (!n || arg[0] != '-') return false;
    if ((k = find_opt(arg, n)) >= 0) { *m = (struct match){opt_act[k], opt_str[k], false, NULL}; return true; }
    if (n == 1) return false;
    const char *eq = strchr(arg, '=');
    if (eq && (k = find_opt(arg, (size_t)(eq - arg))) >= 0) { *m = (struct match){opt_act[k], opt_str[k], true, eq + 1}; return true; }
    size_t prefix = eq ? (size_t)(eq - arg) : n, found = 0;
    struct match hits[NOPT];
    for (size_t i = 0; i < NOPT; i++) {
        if (arg[1] != '-' && strlen(opt_str[i]) == 2 && memcmp(opt_str[i], arg, 2) == 0)
            hits[found++] = (struct match){opt_act[i], opt_str[i], false, arg + 2};
        else if (strncmp(opt_str[i], arg, prefix) == 0)
            hits[found++] = (struct match){opt_act[i], opt_str[i], eq != NULL, eq ? eq + 1 : NULL};
    }
    if (found > 1 && consume) {
        struct text t = {.n = 0};
        puts_(&t, "ambiguous option: ");
        puts_(&t, arg);
        puts_(&t, " could match ");
        for (size_t i = 0; i < found; i++) { if (i) puts_(&t, ", "); puts_(&t, hits[i].os); }
        usage_error(&t);
    }
    if (found) { *m = hits[0]; return true; }
    if (is_digit(arg[1]) || (arg[1] == '.' && is_digit(arg[2]))) return false;   /* negative number */
    if (strchr(arg, ' ')) return false;
    *m = (struct match){-1, arg, false, NULL};
    return true;
}

static void parse_cli(int argc, char **argv, struct options *o)
{
    static struct text extras;
    static char joined[4096];
    size_t n = argc > 0 ? (size_t)argc - 1 : 0, split = n;
    char **args = argv + (argc > 0);
    struct match m;
    const char *slash = argc > 0 && argv[0] ? strrchr(argv[0], '/') : NULL;
    prog = argc > 0 && argv[0] ? (slash ? slash + 1 : argv[0]) : "";
    for (size_t i = 0; i < n; i++) if (strcmp(args[i], "--") == 0) { split = i; break; }
    extras.n = 0;
    for (size_t i = 0; i < n;) {
        if (i >= split || !classify(args[i], &m, true)) {
            if (extras.n) put(&extras, " ", 1);
            puts_(&extras, args[i++]);
            continue;
        }
        int pending = -1;
        const char *value = NULL;
        size_t stop = i + 1;
        for (;;) {
            if (m.act < 0) { if (extras.n) put(&extras, " ", 1); puts_(&extras, args[i]); break; }
            if (m.explicit_arg) {
                if (!act_value[m.act] && m.os[1] != '-' && m.explicit_arg[0]) {
                    if (m.eq || m.explicit_arg[0] == '-') argument_error(m.act, "ignored explicit argument ", m.explicit_arg);
                    if (pending < 0) pending = m.act;
                    char two[3] = {'-', m.explicit_arg[0], 0};
                    int k = find_opt(two, 2);
                    if (k < 0) {
                        snprintf(joined, sizeof joined, "-%s", m.explicit_arg);
                        if (extras.n) put(&extras, " ", 1);
                        puts_(&extras, joined);
                        break;
                    }
                    m.act = opt_act[k];
                    m.os = opt_str[k];
                    m.explicit_arg++;
                    if (!*m.explicit_arg) { m.eq = false; m.explicit_arg = NULL; }
                    else if (*m.explicit_arg == '=') { m.eq = true; m.explicit_arg++; }
                    else m.eq = false;
                    continue;
                }
                if (!act_value[m.act]) argument_error(m.act, "ignored explicit argument ", m.explicit_arg);
                if (pending < 0) { pending = m.act; value = m.explicit_arg; }
                break;
            }
            if (act_value[m.act]) {
                struct match next;
                if (i + 1 >= n || i + 1 == split || (i + 1 < split && classify(args[i + 1], &next, false)))
                    argument_error(m.act, "expected one argument", NULL);
                stop = i + 2;
                if (pending < 0) { pending = m.act; value = args[i + 1]; }
            } else if (pending < 0) {
                pending = m.act;
            }
            break;
        }
        if (pending == A_HELP) print_help();
        if (pending == A_GAME) o->game = true;
        else if (pending >= 0) { o->value[pending] = value; o->have_command |= pending == A_COMMAND; }
        i = stop;
    }
    if (!o->have_command) {
        struct text t = {.n = 0};
        puts_(&t, "the following arguments are required: --command");
        usage_error(&t);
    }
    if (extras.n) {
        struct text t = {.n = 0};
        puts_(&t, "unrecognized arguments: ");
        put(&t, extras.s, extras.n);
        usage_error(&t);
    }
}

/* ---- main ------------------------------------------------------------------------------ */

static int spawn_request(const char *command, const char *workdir, bool game, struct request *r)
{
    char *native_argv[] = {"/bin/sh", "-c", (char *)command, NULL};
    char *legacy_argv[] = {"/usr/libexec/claw-app-runtime", "--game-shell", "-c", (char *)command, NULL};
    const bool legacy = game &&
        access("/usr/libexec/claw-app-runtime", X_OK) == 0 &&
        (access("/run/claw/apps/usr/bin/sh", X_OK) == 0 ||
         access("/run/claw/home-shared/void/usr/bin/sh", X_OK) == 0);
    char **argv = legacy ? legacy_argv : native_argv;
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);   /* Popen(restore_signals=True) */
    sigaddset(&defaults, SIGXFSZ);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGINT);
    posix_spawn_file_actions_init(&fa);
    for (int fd = 0; fd < 3; fd++) posix_spawn_file_actions_addopen(&fa, fd, "/dev/null", O_RDWR, 0);
    posix_spawn_file_actions_addchdir_np(&fa, workdir);
    posix_spawnattr_init(&at);
    posix_spawnattr_setsigdefault(&at, &defaults);
    posix_spawnattr_setsigmask(&at, &base_mask);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
    int err = posix_spawn(&r->pid, argv[0], &fa, &at, argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    if (err) return err;
    r->pidfd = pidfd_of(r->pid);
    r->done = false;
    return 0;
}

static void open_proc_root(const char *root)
{
    if (proc_fd >= 0) close(proc_fd);
    proc_fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

/* Held by the launcher until exit. Never unlink a lock another caller may have opened. */
static bool lock_steam_app(const char *id)
{
    const char *dir = getenv("XDG_RUNTIME_DIR");
    char fallback[64], path[PATH_MAX];
    if (!dir || !*dir) {
        snprintf(fallback, sizeof fallback, "/run/user/%lu", (unsigned long)getuid());
        dir = fallback;
    }
    while (*id == '0') id++;
    if ((size_t)snprintf(path, sizeof path, "%s/claw-launch-steam-%s.lock", dir, id) >= sizeof path)
        return false;
    if (mkdir(dir, 0700) < 0 && errno != EEXIST) return false;
    int fd = open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return true;
    close(fd);
    return false;
}

#ifdef CLAW_LAUNCH_TEST
#define main claw_launch_main
#endif
int main(int argc, char **argv)
{
    struct sigaction child = {.sa_handler = SIG_DFL};
    sigemptyset(&child.sa_mask);
    if (sigaction(SIGCHLD, &child, NULL) < 0) return 1;
    struct sigaction ignore = {.sa_handler = SIG_IGN}, cancel = {.sa_handler = on_cancel, .sa_flags = SA_RESTART};
    struct options o = {.value = {[A_WORKDIR] = DEFAULT_WORKDIR, [A_STEAM] = "", [A_FILE] = ""}};
    sigaction(SIGPIPE, &ignore, NULL);   /* as the Python runtime does */
    sigaction(SIGXFSZ, &ignore, NULL);
    parse_cli(argc, argv, &o);
    const char *app_id = o.value[A_STEAM];
    const char *game_file = o.value[A_FILE];
    if (*app_id && !(app_id = canonical_app_id(app_id))) {
        struct text t = {.n = 0};
        puts_(&t, "Steam app ID must be a positive integer");
        usage_error(&t);
    }

    sigprocmask(SIG_SETMASK, NULL, &base_mask);
    cancel_mask = base_mask;
    sigaddset(&cancel_mask, SIGTERM);
    sigaddset(&cancel_mask, SIGINT);
    sigemptyset(&cancel.sa_mask);
    sigaction(SIGTERM, &cancel, NULL);
    sigaction(SIGINT, &cancel, NULL);
    close_from(3);
    if (*app_id && !lock_steam_app(app_id)) return 1;

    const char *root = getenv("CLAW_PROC_ROOT"), *session = getenv("CLAW_GAME_SESSION_PATH");
    open_proc_root(root && *root ? root : "/proc");
    if (session && *session) session_path = session;

    /* A game without a Steam ID or wrapper file cannot be attributed: observe it like an app. */
    bool attributable = o.game && (*app_id || *game_file);
    static char selected[PATH_MAX * 2];
    struct live live = {0};
    if (attributable && *app_id) live.scanner.app_id = app_id;
    if (attributable && *game_file) {
        wrapper_workdir = o.value[A_WORKDIR];
        live.scanner.game_file = game_file;
        if (py_realpath(game_file, strlen(game_file), wrapper_workdir, selected, sizeof selected)) live.scanner.selected = selected;
    }
    static struct idset baseline;
    scanner_scan(&live.scanner, &baseline, NULL, NULL);
    live.scanner.baseline = &baseline;
    if (got_sig) return 128 + got_sig;

    struct request request = {.pidfd = -1};
    if (attributable) {
        unsigned char bytes[16];
        ssize_t n;
        do n = getrandom(bytes, sizeof bytes, 0); while (n < 0 && errno == EINTR && !got_sig);
        if (got_sig) return 128 + got_sig;
        if (n != sizeof bytes) return 1;
        for (size_t i = 0; i < sizeof bytes; i++)
            snprintf(live.scanner.token + 2 * i, 3, "%02x", bytes[i]);
        if (setenv("CLAW_LAUNCH_TOKEN", live.scanner.token, 1) < 0) return 1;
    }
    if (spawn_request(o.value[A_COMMAND], o.value[A_WORKDIR], o.game, &request)) return 1;
    int result;
    if (attributable) {
        live.request = &request;
        char name[24];
        snprintf(name, sizeof name, "%ld", (long)request.pid);
        live.has_identity = read_identity_name(name, &live.identity, true);
        if (live.has_identity) live.scanner.request = &live.identity;
        struct observer ob = {.ctx = &live, .app_id = live.scanner.app_id, .scan = live_scan, .alive = live_alive, .is_owned = live_owned,
                              .stop = live_stop, .cancel_request = live_cancel, .poll_request = live_poll,
                              .now = live_now, .sleep = live_sleep, .cancelled = live_cancelled,
                              .startup_timeout = STARTUP_TIMEOUT, .owned = {0}};
        result = observe_game(&ob, &baseline);
    } else {
        while (!got_sig && !request_poll(&request))
            wait_event(request.pidfd, request.pidfd >= 0 ? -1 : .2);
        if (got_sig) {
            /* System applications belong to this candidate-owned group. */
            stop_group(&request);
            result = 128 + got_sig;
        } else result = request.status;
    }
    if (request_poll(&request) && (!request.stopping_group || !group_has_workers(request.pid)))
        while (waitpid(request.pid, NULL, 0) < 0 && errno == EINTR) {}
    if (request.pidfd >= 0) close(request.pidfd);
    return result;
}
