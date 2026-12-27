/* claw-panels - headless Wi-Fi, Bluetooth and Screencast actions for the Claw SDL launcher.
 *
 * C17/libc replacement for integration/panels.py with the same protocol:
 *   argv   claw-panels --kind KIND --operation OPERATION   (ignored, like the Python)
 *   stdin  one JSON object {"kind","operation","id","name","secret"[,"link"]}, at most 16384 bytes;
 *          kind Wifi|Bluetooth|Cast|Lanes (LaneVertex); link "1".."3" picks the Wi-Fi card
 *   stdout "STATE\t<0|1>\t<status>\t<error>[\t<cards>]\n", then at most 1024 lines
 *          "ITEM\t<id>\t<label>\t<detail>\t<connected>\t<remembered>\t<needs_secret>[\t<links>]\n";
 *          the bracketed Wi-Fi card fields appear only while more than one card is plugged in;
 *          text is percent-encoded like urllib.parse.quote(value, safe='')
 *   exit   0, or 1 after printing "Invalid panel request"
 *
 * NetworkManager and BlueZ are reached with a minimal D-Bus client on the system bus (the
 * Python used libnm and Gio), so a Wi-Fi password only travels inside one D-Bus message to
 * NetworkManager: never through argv, the environment, a file or a log. Helper programs keep
 * their argv, environment and timeouts; no shell is ever involved. Error texts reproduce the
 * Python ones (GLib/libnm error formats, subprocess messages, decode errors).
 *
 * Deliberately stricter than the Python: the request must be UTF-8 JSON (optional BOM) without
 * NaN/Infinity or lone surrogates, and id/name/secret must be strings when present; anything
 * else is "Invalid panel request". Only unix: bus addresses are supported (the system bus).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>

extern char **environ;

#ifndef BIN /* the tests point it at a path that does not exist */
#define BIN "/home/claw/.local/bin"
#endif
#define ARENA_LIMIT ((size_t)256 << 20)   /* everything this process may hold at once */
#define CAPTURE_LIMIT ((size_t)16 << 20)  /* per captured stdout/stderr of a helper */
#define MESSAGE_LIMIT ((size_t)64 << 20)  /* one D-Bus message */
#define JSON_DEPTH 10000                  /* > the 8192 levels a 16 KiB request can nest */
enum { REQUEST_LIMIT = 16384, FIELD_LIMIT = 1024, ITEM_LIMIT = 1024, ERROR_LIMIT = 300 };
enum { NM_TIMEOUT = 25000 };              /* libnm NM_DBUS_DEFAULT_TIMEOUT_MSEC */

/* ------------------------------------------------------------------ memory, strings, errors */

typedef struct { const char *p; size_t n; } sv;
#define LIT(s) ((sv){ (s), sizeof(s) - 1 })

static const char INVALID[] = "STATE\t0\tUnavailable\tInvalid%20panel%20request\n";

static void write_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0) {
            if (errno == EINTR) continue;
            return;
        }
        p += k;
        n -= (size_t)k;
    }
}

static _Noreturn void out_of_memory(void)
{
    write_all(STDOUT_FILENO, INVALID, sizeof INVALID - 1);
    _exit(1);
}

/* Bump allocator: a short-lived process needs no frees, only a hard cap. */
struct chunk { struct chunk *next; size_t size; };
_Static_assert(sizeof(struct chunk) % 16 == 0, "chunk header keeps 16-byte alignment");
#define CHUNK_DATA(c) ((unsigned char *)(c) + sizeof(struct chunk))
static struct { struct chunk *head; unsigned char *cur, *end; size_t total; } arena;
typedef struct { struct chunk *head; unsigned char *cur; } mark;

static void *xalloc(size_t n)
{
    if (n > ARENA_LIMIT) out_of_memory();
    n = (n + 15) & ~(size_t)15;
    if (!arena.cur || (size_t)(arena.end - arena.cur) < n) {
        size_t size = n < 65536 ? 65536 : n;
        if (size > ARENA_LIMIT - arena.total) out_of_memory();
        struct chunk *c = malloc(sizeof *c + size);
        if (!c) out_of_memory();
        c->next = arena.head;
        c->size = size;
        arena.head = c;
        arena.total += size;
        arena.cur = CHUNK_DATA(c);
        arena.end = arena.cur + size;
    }
    void *p = arena.cur;
    arena.cur += n;
    return p;
}

static mark arena_mark(void) { return (mark){ arena.head, arena.cur }; }

static void arena_release(mark m)
{
    while (arena.head && arena.head != m.head) {
        struct chunk *c = arena.head;
        arena.head = c->next;
        arena.total -= c->size;
        explicit_bzero(CHUNK_DATA(c), c->size);
        free(c);
    }
    arena.cur = m.cur;
    arena.end = arena.head ? CHUNK_DATA(arena.head) + arena.head->size : NULL;
}

/* Wipes everything (the request and its password included) before exit. */
static void arena_wipe(void) { arena_release((mark){ NULL, NULL }); }

static char *sdup(const char *p, size_t n)
{
    char *c = xalloc(n + 1);
    if (n) memcpy(c, p, n);
    c[n] = 0;
    return c;
}
static sv svdup(sv s) { return (sv){ sdup(s.p, s.n), s.n }; }
static sv svz(const char *z) { return (sv){ z, strlen(z) }; }
static bool sveq(sv a, sv b) { return a.n == b.n && (!a.n || !memcmp(a.p, b.p, a.n)); }
static bool sveqz(sv a, const char *z) { return sveq(a, svz(z)); }
static bool svpre(sv a, const char *z)
{
    size_t n = strlen(z);
    return a.n >= n && !memcmp(a.p, z, n);
}

/* Growable byte buffer; old storage is wiped because it may hold a password. */
typedef struct { char *p; size_t n, cap; } buf;

static void buf_grow(buf *b, size_t extra)
{
    if (extra <= b->cap - b->n) return;
    if (extra > ARENA_LIMIT || b->n > ARENA_LIMIT - extra) out_of_memory();
    size_t cap = b->cap ? b->cap : 256;
    while (cap - b->n < extra) cap *= 2;
    char *p = malloc(cap);
    if (!p) out_of_memory();
    if (b->n) memcpy(p, b->p, b->n);
    if (b->p) {
        explicit_bzero(b->p, b->cap);
        free(b->p);
    }
    b->p = p;
    b->cap = cap;
}
static void buf_put(buf *b, const void *p, size_t n)
{
    if (!n) return;
    buf_grow(b, n);
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
static void buf_putc(buf *b, char c) { buf_put(b, &c, 1); }
static void buf_puts(buf *b, const char *z) { buf_put(b, z, strlen(z)); }
static void buf_putsv(buf *b, sv s) { buf_put(b, s.p, s.n); }
static void buf_vprintf(buf *b, const char *fmt, va_list ap)
{
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n <= 0) return;
    buf_grow(b, (size_t)n + 1);
    vsnprintf(b->p + b->n, (size_t)n + 1, fmt, ap);
    b->n += (size_t)n;
}
__attribute__((format(printf, 2, 3))) static void buf_printf(buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    buf_vprintf(b, fmt, ap);
    va_end(ap);
}
static void buf_free(buf *b)
{
    if (b->p) {
        explicit_bzero(b->p, b->cap);
        free(b->p);
    }
    *b = (buf){ 0 };
}
static sv buf_take(buf *b)
{
    sv s = { sdup(b->p ? b->p : "", b->n), b->n };
    buf_free(b);
    return s;
}

/* The pending error (the Python exception text); functions return -1 after setting it. */
static sv g_err;
static int fail_sv(sv s)
{
    g_err = svdup(s);
    return -1;
}
__attribute__((format(printf, 1, 2))) static int fail(const char *fmt, ...)
{
    buf b = { 0 };
    va_list ap;
    va_start(ap, fmt);
    buf_vprintf(&b, fmt, ap);
    va_end(ap);
    g_err = buf_take(&b);
    return -1;
}

/* ------------------------------------------------------------------------------ time */

static double monotonic_real(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void sleep_real(double seconds)
{
    if (!(seconds > 0)) return;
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

/* Milliseconds until the deadline, rounded up; 0 once it has passed. */
static int ms_left(double deadline)
{
    double left = (deadline - monotonic_real()) * 1000.0;
    if (!(left > 0)) return 0;
    if (left > 2e9) return 2000000000;
    int ms = (int)left;
    return ms < left ? ms + 1 : ms;
}

/* ------------------------------------------------------------------------- UTF-8, Python text */

enum { BAD_START, BAD_CONTINUATION, BAD_END };

/* Strict UTF-8 (Unicode table 3-7). Returns the sequence length, or 0 with the length of the
 * maximal invalid subpart in *bad, exactly how CPython reports and replaces errors. */
static size_t u8_next(const unsigned char *s, size_t n, uint32_t *cp, size_t *bad, int *why)
{
    unsigned c = s[0], lo = 0x80, hi = 0xBF;
    size_t need;
    uint32_t v;
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if (c >= 0xC2 && c <= 0xDF) {
        need = 1;
        v = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 2;
        v = c & 0x0F;
        if (c == 0xE0) lo = 0xA0;
        else if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 3;
        v = c & 0x07;
        if (c == 0xF0) lo = 0x90;
        else if (c == 0xF4) hi = 0x8F;
    } else {
        *bad = 1;
        *why = BAD_START;
        return 0;
    }
    for (size_t i = 1; i <= need; i++) {
        if (i >= n) {
            *bad = i;
            *why = BAD_END;
            return 0;
        }
        unsigned d = s[i];
        if (d < lo || d > hi) {
            *bad = i;
            *why = BAD_CONTINUATION;
            return 0;
        }
        lo = 0x80;
        hi = 0xBF;
        v = v << 6 | (d & 0x3F);
    }
    *cp = v;
    return need + 1;
}

static bool u8_valid(const char *p, size_t n)
{
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t bad;
        int why;
        size_t k = u8_next((const unsigned char *)p + i, n - i, &cp, &bad, &why);
        if (!k) return false;
        i += k;
    }
    return true;
}

/* bytes.decode('utf-8') of captured helper output: the UnicodeDecodeError text on failure. */
static int u8_check(sv s)
{
    static const char *const reason[] = { "invalid start byte", "invalid continuation byte",
                                          "unexpected end of data" };
    for (size_t i = 0; i < s.n;) {
        uint32_t cp;
        size_t bad;
        int why;
        size_t k = u8_next((const unsigned char *)s.p + i, s.n - i, &cp, &bad, &why);
        if (k) {
            i += k;
            continue;
        }
        if (bad == 1)
            return fail("'utf-8' codec can't decode byte 0x%02x in position %zu: %s",
                        (unsigned char)s.p[i], i, reason[why]);
        return fail("'utf-8' codec can't decode bytes in position %zu-%zu: %s", i, i + bad - 1,
                    reason[why]);
    }
    return 0;
}

/* Encodes a code point; surrogates become three bytes (WTF-8) like Python keeps them. */
static void u8_put(buf *b, uint32_t c)
{
    char e[4];
    size_t n;
    if (c < 0x80) {
        e[0] = (char)c;
        n = 1;
    } else if (c < 0x800) {
        e[0] = (char)(0xC0 | c >> 6);
        e[1] = (char)(0x80 | (c & 0x3F));
        n = 2;
    } else if (c < 0x10000) {
        e[0] = (char)(0xE0 | c >> 12);
        e[1] = (char)(0x80 | (c >> 6 & 0x3F));
        e[2] = (char)(0x80 | (c & 0x3F));
        n = 3;
    } else {
        e[0] = (char)(0xF0 | c >> 18);
        e[1] = (char)(0x80 | (c >> 12 & 0x3F));
        e[2] = (char)(0x80 | (c >> 6 & 0x3F));
        e[3] = (char)(0x80 | (c & 0x3F));
        n = 4;
    }
    buf_put(b, e, n);
}

/* Decodes one code point of text known to be (WTF-)8 well formed. */
static uint32_t u8_get(const char *p, size_t n, size_t *i)
{
    const unsigned char *s = (const unsigned char *)p;
    uint32_t c = s[*i];
    size_t k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (*i + k > n) k = n - *i;
    if (k == 1) {
        *i += 1;
        return c;
    }
    c &= k == 2 ? 0x1F : k == 3 ? 0x0F : 0x07;
    for (size_t j = 1; j < k; j++) c = c << 6 | (s[*i + j] & 0x3F);
    *i += k;
    return c;
}

/* bytes.decode('utf-8', 'replace'): one U+FFFD per maximal invalid subpart. */
static sv u8_replace(const unsigned char *p, size_t n)
{
    buf b = { 0 };
    for (size_t i = 0; i < n;) {
        uint32_t cp;
        size_t bad;
        int why;
        size_t k = u8_next(p + i, n - i, &cp, &bad, &why);
        if (k) {
            buf_put(&b, p + i, k);
            i += k;
        } else {
            buf_puts(&b, "\xEF\xBF\xBD");
            i += bad;
        }
    }
    return buf_take(&b);
}

/* s[:chars] on a Python str. */
static sv u8_head(sv s, size_t chars)
{
    size_t i = 0;
    for (size_t c = 0; i < s.n && c < chars; c++) u8_get(s.p, s.n, &i);
    return (sv){ s.p, i };
}

/* str.casefold() tables generated from Python 3.14 (Unicode 16.0.0) and verified for every
 * code point: runs map lo..lo+span (every step-th code point) by delta; multi are expansions. */
struct fold_run { uint32_t lo; uint16_t span; int32_t delta; uint8_t step; };
struct fold_multi { uint32_t cp; uint16_t to[3]; };
static const struct fold_run fold_runs[] = {
    {0x41,25,32,1},{0xb5,0,775,1},{0xc0,22,32,1},{0xd8,6,32,1},{0x100,46,1,2},{0x132,4,1,2},
    {0x139,14,1,2},{0x14a,44,1,2},{0x178,0,-121,1},{0x179,4,1,2},{0x17f,0,-268,1},{0x181,0,210,1},
    {0x182,2,1,2},{0x186,0,206,1},{0x187,0,1,1},{0x189,1,205,1},{0x18b,0,1,1},{0x18e,0,79,1},
    {0x18f,0,202,1},{0x190,0,203,1},{0x191,0,1,1},{0x193,0,205,1},{0x194,0,207,1},{0x196,0,211,1},
    {0x197,0,209,1},{0x198,0,1,1},{0x19c,0,211,1},{0x19d,0,213,1},{0x19f,0,214,1},{0x1a0,4,1,2},
    {0x1a6,0,218,1},{0x1a7,0,1,1},{0x1a9,0,218,1},{0x1ac,0,1,1},{0x1ae,0,218,1},{0x1af,0,1,1},
    {0x1b1,1,217,1},{0x1b3,2,1,2},{0x1b7,0,219,1},{0x1b8,0,1,1},{0x1bc,0,1,1},{0x1c4,0,2,1},
    {0x1c5,0,1,1},{0x1c7,0,2,1},{0x1c8,0,1,1},{0x1ca,0,2,1},{0x1cb,16,1,2},{0x1de,16,1,2},
    {0x1f1,0,2,1},{0x1f2,2,1,2},{0x1f6,0,-97,1},{0x1f7,0,-56,1},{0x1f8,38,1,2},{0x220,0,-130,1},
    {0x222,16,1,2},{0x23a,0,10795,1},{0x23b,0,1,1},{0x23d,0,-163,1},{0x23e,0,10792,1},{0x241,0,1,1},
    {0x243,0,-195,1},{0x244,0,69,1},{0x245,0,71,1},{0x246,8,1,2},{0x345,0,116,1},{0x370,2,1,2},
    {0x376,0,1,1},{0x37f,0,116,1},{0x386,0,38,1},{0x388,2,37,1},{0x38c,0,64,1},{0x38e,1,63,1},
    {0x391,16,32,1},{0x3a3,8,32,1},{0x3c2,0,1,1},{0x3cf,0,8,1},{0x3d0,0,-30,1},{0x3d1,0,-25,1},
    {0x3d5,0,-15,1},{0x3d6,0,-22,1},{0x3d8,22,1,2},{0x3f0,0,-54,1},{0x3f1,0,-48,1},{0x3f4,0,-60,1},
    {0x3f5,0,-64,1},{0x3f7,0,1,1},{0x3f9,0,-7,1},{0x3fa,0,1,1},{0x3fd,2,-130,1},{0x400,15,80,1},
    {0x410,31,32,1},{0x460,32,1,2},{0x48a,52,1,2},{0x4c0,0,15,1},{0x4c1,12,1,2},{0x4d0,94,1,2},
    {0x531,37,48,1},{0x10a0,37,7264,1},{0x10c7,0,7264,1},{0x10cd,0,7264,1},{0x13f8,5,-8,1},
    {0x1c80,0,-6222,1},{0x1c81,0,-6221,1},{0x1c82,0,-6212,1},{0x1c83,1,-6210,1},{0x1c85,0,-6211,1},
    {0x1c86,0,-6204,1},{0x1c87,0,-6180,1},{0x1c88,0,35267,1},{0x1c89,0,1,1},{0x1c90,42,-3008,1},
    {0x1cbd,2,-3008,1},{0x1e00,148,1,2},{0x1e9b,0,-58,1},{0x1ea0,94,1,2},{0x1f08,7,-8,1},
    {0x1f18,5,-8,1},{0x1f28,7,-8,1},{0x1f38,7,-8,1},{0x1f48,5,-8,1},{0x1f59,6,-8,2},{0x1f68,7,-8,1},
    {0x1fb8,1,-8,1},{0x1fba,1,-74,1},{0x1fbe,0,-7173,1},{0x1fc8,3,-86,1},{0x1fd8,1,-8,1},
    {0x1fda,1,-100,1},{0x1fe8,1,-8,1},{0x1fea,1,-112,1},{0x1fec,0,-7,1},{0x1ff8,1,-128,1},
    {0x1ffa,1,-126,1},{0x2126,0,-7517,1},{0x212a,0,-8383,1},{0x212b,0,-8262,1},{0x2132,0,28,1},
    {0x2160,15,16,1},{0x2183,0,1,1},{0x24b6,25,26,1},{0x2c00,47,48,1},{0x2c60,0,1,1},
    {0x2c62,0,-10743,1},{0x2c63,0,-3814,1},{0x2c64,0,-10727,1},{0x2c67,4,1,2},{0x2c6d,0,-10780,1},
    {0x2c6e,0,-10749,1},{0x2c6f,0,-10783,1},{0x2c70,0,-10782,1},{0x2c72,0,1,1},{0x2c75,0,1,1},
    {0x2c7e,1,-10815,1},{0x2c80,98,1,2},{0x2ceb,2,1,2},{0x2cf2,0,1,1},{0xa640,44,1,2},
    {0xa680,26,1,2},{0xa722,12,1,2},{0xa732,60,1,2},{0xa779,2,1,2},{0xa77d,0,-35332,1},
    {0xa77e,8,1,2},{0xa78b,0,1,1},{0xa78d,0,-42280,1},{0xa790,2,1,2},{0xa796,18,1,2},
    {0xa7aa,0,-42308,1},{0xa7ab,0,-42319,1},{0xa7ac,0,-42315,1},{0xa7ad,0,-42305,1},
    {0xa7ae,0,-42308,1},{0xa7b0,0,-42258,1},{0xa7b1,0,-42282,1},{0xa7b2,0,-42261,1},
    {0xa7b3,0,928,1},{0xa7b4,14,1,2},{0xa7c4,0,-48,1},{0xa7c5,0,-42307,1},{0xa7c6,0,-35384,1},
    {0xa7c7,2,1,2},{0xa7cb,0,-42343,1},{0xa7cc,0,1,1},{0xa7d0,0,1,1},{0xa7d6,4,1,2},
    {0xa7dc,0,-42561,1},{0xa7f5,0,1,1},{0xab70,79,-38864,1},{0xff21,25,32,1},{0x10400,39,40,1},
    {0x104b0,35,40,1},{0x10570,10,39,1},{0x1057c,14,39,1},{0x1058c,6,39,1},{0x10594,1,39,1},
    {0x10c80,50,64,1},{0x10d50,21,32,1},{0x118a0,31,32,1},{0x16e40,31,32,1},{0x1e900,33,34,1},
};
static const struct fold_multi fold_multi[] = {
    {0xdf,{0x73,0x73,0}},{0x130,{0x69,0x307,0}},{0x149,{0x2bc,0x6e,0}},{0x1f0,{0x6a,0x30c,0}},
    {0x390,{0x3b9,0x308,0x301}},{0x3b0,{0x3c5,0x308,0x301}},{0x587,{0x565,0x582,0}},
    {0x1e96,{0x68,0x331,0}},{0x1e97,{0x74,0x308,0}},{0x1e98,{0x77,0x30a,0}},{0x1e99,{0x79,0x30a,0}},
    {0x1e9a,{0x61,0x2be,0}},{0x1e9e,{0x73,0x73,0}},{0x1f50,{0x3c5,0x313,0}},
    {0x1f52,{0x3c5,0x313,0x300}},{0x1f54,{0x3c5,0x313,0x301}},{0x1f56,{0x3c5,0x313,0x342}},
    {0x1f80,{0x1f00,0x3b9,0}},{0x1f81,{0x1f01,0x3b9,0}},{0x1f82,{0x1f02,0x3b9,0}},
    {0x1f83,{0x1f03,0x3b9,0}},{0x1f84,{0x1f04,0x3b9,0}},{0x1f85,{0x1f05,0x3b9,0}},
    {0x1f86,{0x1f06,0x3b9,0}},{0x1f87,{0x1f07,0x3b9,0}},{0x1f88,{0x1f00,0x3b9,0}},
    {0x1f89,{0x1f01,0x3b9,0}},{0x1f8a,{0x1f02,0x3b9,0}},{0x1f8b,{0x1f03,0x3b9,0}},
    {0x1f8c,{0x1f04,0x3b9,0}},{0x1f8d,{0x1f05,0x3b9,0}},{0x1f8e,{0x1f06,0x3b9,0}},
    {0x1f8f,{0x1f07,0x3b9,0}},{0x1f90,{0x1f20,0x3b9,0}},{0x1f91,{0x1f21,0x3b9,0}},
    {0x1f92,{0x1f22,0x3b9,0}},{0x1f93,{0x1f23,0x3b9,0}},{0x1f94,{0x1f24,0x3b9,0}},
    {0x1f95,{0x1f25,0x3b9,0}},{0x1f96,{0x1f26,0x3b9,0}},{0x1f97,{0x1f27,0x3b9,0}},
    {0x1f98,{0x1f20,0x3b9,0}},{0x1f99,{0x1f21,0x3b9,0}},{0x1f9a,{0x1f22,0x3b9,0}},
    {0x1f9b,{0x1f23,0x3b9,0}},{0x1f9c,{0x1f24,0x3b9,0}},{0x1f9d,{0x1f25,0x3b9,0}},
    {0x1f9e,{0x1f26,0x3b9,0}},{0x1f9f,{0x1f27,0x3b9,0}},{0x1fa0,{0x1f60,0x3b9,0}},
    {0x1fa1,{0x1f61,0x3b9,0}},{0x1fa2,{0x1f62,0x3b9,0}},{0x1fa3,{0x1f63,0x3b9,0}},
    {0x1fa4,{0x1f64,0x3b9,0}},{0x1fa5,{0x1f65,0x3b9,0}},{0x1fa6,{0x1f66,0x3b9,0}},
    {0x1fa7,{0x1f67,0x3b9,0}},{0x1fa8,{0x1f60,0x3b9,0}},{0x1fa9,{0x1f61,0x3b9,0}},
    {0x1faa,{0x1f62,0x3b9,0}},{0x1fab,{0x1f63,0x3b9,0}},{0x1fac,{0x1f64,0x3b9,0}},
    {0x1fad,{0x1f65,0x3b9,0}},{0x1fae,{0x1f66,0x3b9,0}},{0x1faf,{0x1f67,0x3b9,0}},
    {0x1fb2,{0x1f70,0x3b9,0}},{0x1fb3,{0x3b1,0x3b9,0}},{0x1fb4,{0x3ac,0x3b9,0}},
    {0x1fb6,{0x3b1,0x342,0}},{0x1fb7,{0x3b1,0x342,0x3b9}},{0x1fbc,{0x3b1,0x3b9,0}},
    {0x1fc2,{0x1f74,0x3b9,0}},{0x1fc3,{0x3b7,0x3b9,0}},{0x1fc4,{0x3ae,0x3b9,0}},
    {0x1fc6,{0x3b7,0x342,0}},{0x1fc7,{0x3b7,0x342,0x3b9}},{0x1fcc,{0x3b7,0x3b9,0}},
    {0x1fd2,{0x3b9,0x308,0x300}},{0x1fd3,{0x3b9,0x308,0x301}},{0x1fd6,{0x3b9,0x342,0}},
    {0x1fd7,{0x3b9,0x308,0x342}},{0x1fe2,{0x3c5,0x308,0x300}},{0x1fe3,{0x3c5,0x308,0x301}},
    {0x1fe4,{0x3c1,0x313,0}},{0x1fe6,{0x3c5,0x342,0}},{0x1fe7,{0x3c5,0x308,0x342}},
    {0x1ff2,{0x1f7c,0x3b9,0}},{0x1ff3,{0x3c9,0x3b9,0}},{0x1ff4,{0x3ce,0x3b9,0}},
    {0x1ff6,{0x3c9,0x342,0}},{0x1ff7,{0x3c9,0x342,0x3b9}},{0x1ffc,{0x3c9,0x3b9,0}},
    {0xfb00,{0x66,0x66,0}},{0xfb01,{0x66,0x69,0}},{0xfb02,{0x66,0x6c,0}},{0xfb03,{0x66,0x66,0x69}},
    {0xfb04,{0x66,0x66,0x6c}},{0xfb05,{0x73,0x74,0}},{0xfb06,{0x73,0x74,0}},{0xfb13,{0x574,0x576,0}},
    {0xfb14,{0x574,0x565,0}},{0xfb15,{0x574,0x56b,0}},{0xfb16,{0x57e,0x576,0}},
    {0xfb17,{0x574,0x56d,0}},
};

static void fold_put(buf *b, uint32_t c)
{
    size_t lo = 0, hi = sizeof fold_multi / sizeof *fold_multi;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (fold_multi[mid].cp == c) {
            for (int i = 0; i < 3 && fold_multi[mid].to[i]; i++) u8_put(b, fold_multi[mid].to[i]);
            return;
        }
        if (fold_multi[mid].cp < c) lo = mid + 1;
        else hi = mid;
    }
    lo = 0;
    hi = sizeof fold_runs / sizeof *fold_runs;
    while (lo < hi) { /* last run starting at or before c */
        size_t mid = (lo + hi) / 2;
        if (fold_runs[mid].lo <= c) lo = mid + 1;
        else hi = mid;
    }
    if (lo) {
        const struct fold_run *r = &fold_runs[lo - 1];
        if (c - r->lo <= r->span && (c - r->lo) % r->step == 0) c = (uint32_t)((int32_t)c + r->delta);
    }
    u8_put(b, c);
}

static sv casefold(sv s)
{
    buf b = { 0 };
    for (size_t i = 0; i < s.n;) fold_put(&b, u8_get(s.p, s.n, &i));
    return buf_take(&b);
}

/* UTF-8 byte order is code point order, so this is Python's str comparison. */
static int textcmp(sv a, sv b)
{
    size_t n = a.n < b.n ? a.n : b.n;
    int c = n ? memcmp(a.p, b.p, n) : 0;
    return c ? c : (a.n > b.n) - (a.n < b.n);
}

static bool py_space(uint32_t c)
{
    return (c >= 9 && c <= 13) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* str.strip() */
static sv py_strip(sv s)
{
    size_t b = 0, e = s.n;
    while (b < e) {
        size_t i = b;
        if (!py_space(u8_get(s.p, e, &i))) break;
        b = i;
    }
    while (e > b) {
        size_t j = e - 1;
        while (j > b && ((unsigned char)s.p[j] & 0xC0) == 0x80) j--;
        size_t i = j;
        if (!py_space(u8_get(s.p, e, &i))) break;
        e = j;
    }
    return (sv){ s.p + b, e - b };
}

/* str.isprintable() for the repr() of argv in error texts: exact for ASCII and Latin-1;
 * other control, format, separator, surrogate, private-use and noncharacter code points are
 * escaped too, unassigned ones inside assigned planes are not (Python would escape them). */
static bool py_printable(uint32_t c)
{
    if (c < 0x20 || (c >= 0x7F && c < 0xA1) || c == 0xAD) return false;
    if ((c >= 0x600 && c <= 0x605) || c == 0x61C || c == 0x6DD || c == 0x70F || c == 0x890 ||
        c == 0x891 || c == 0x8E2 || c == 0x1680 || c == 0x180E || (c >= 0x2000 && c <= 0x200F) ||
        (c >= 0x2028 && c <= 0x202F) || (c >= 0x205F && c <= 0x206F) || c == 0x3000 ||
        (c >= 0xD800 && c <= 0xF8FF) || (c >= 0xFDD0 && c <= 0xFDEF) || c == 0xFEFF ||
        (c >= 0xFFF9 && c <= 0xFFFB) || (c & 0xFFFE) == 0xFFFE)
        return false;
    if (c == 0x110BD || c == 0x110CD || (c >= 0x13430 && c <= 0x1343F) ||
        (c >= 0x1BCA0 && c <= 0x1BCA3) || (c >= 0x1D173 && c <= 0x1D17A) ||
        (c >= 0x323B0 && c < 0xE0100) || c > 0xE01EF)
        return false;
    return true;
}

/* repr(str) */
static void py_repr(buf *b, sv s)
{
    char q = memchr(s.p, '\'', s.n) && !memchr(s.p, '"', s.n) ? '"' : '\'';
    buf_putc(b, q);
    for (size_t i = 0; i < s.n;) {
        uint32_t c = u8_get(s.p, s.n, &i);
        if (c == (uint32_t)q || c == '\\') {
            buf_putc(b, '\\');
            buf_putc(b, (char)c);
        } else if (c == '\t') buf_puts(b, "\\t");
        else if (c == '\n') buf_puts(b, "\\n");
        else if (c == '\r') buf_puts(b, "\\r");
        else if (c < 0x20 || c == 0x7F) buf_printf(b, "\\x%02x", (unsigned)c);
        else if (c < 0x7F || py_printable(c)) u8_put(b, c);
        else if (c <= 0xFF) buf_printf(b, "\\x%02x", (unsigned)c);
        else if (c <= 0xFFFF) buf_printf(b, "\\u%04x", (unsigned)c);
        else buf_printf(b, "\\U%08x", (unsigned)c);
    }
    buf_putc(b, q);
}

/* str(list_of_str) as used by subprocess exception texts. */
static void py_argv(buf *b, const char *const argv[])
{
    buf_putc(b, '[');
    for (size_t i = 0; argv[i]; i++) {
        if (i) buf_puts(b, ", ");
        py_repr(b, svz(argv[i]));
    }
    buf_putc(b, ']');
}

/* urllib.parse.quote(value, safe=''); fails like Python's encode() on a lone surrogate. */
static int quote(buf *b, sv s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < s.n; i++) {
        unsigned char c = (unsigned char)s.p[i];
        if (c == 0xED && i + 1 < s.n && ((unsigned char)s.p[i + 1] & 0xE0) == 0xA0) return -1;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '_' || c == '.' || c == '-' || c == '~') {
            buf_putc(b, (char)c);
        } else {
            char e[3] = { '%', hex[c >> 4], hex[c & 15] };
            buf_put(b, e, 3);
        }
    }
    return 0;
}

/* str.replace(old, new); byte matching is exact on well-formed UTF-8. */
static sv replace_all(sv s, sv old, sv new)
{
    if (!old.n) return s;
    buf b = { 0 };
    size_t i = 0;
    while (i < s.n) {
        if (s.n - i >= old.n && !memcmp(s.p + i, old.p, old.n)) {
            buf_putsv(&b, new);
            i += old.n;
        } else {
            buf_putc(&b, s.p[i++]);
        }
    }
    return buf_take(&b);
}

/* ------------------------------------------------------------------------------------ JSON */

/* Parser over code points that follows CPython's json scanner, so wlr-randr output errors read
 * exactly like JSONDecodeError. Requests use strict mode: no NaN/Infinity, no lone surrogates. */
enum { J_NULL, J_FALSE, J_TRUE, J_INT, J_FLOAT, J_STR, J_ARR, J_OBJ, J_NAN, J_INF, J_NINF };
typedef struct jv {
    uint8_t t;
    bool lone;     /* string holds a lone surrogate (WTF-8) */
    uint32_t n;    /* string bytes, array items or object pairs */
    const char *s; /* string bytes or number text */
    struct jv *k;  /* items, or key/value pairs */
} jv;

typedef struct {
    const uint32_t *c;
    size_t len;
    bool strict;
    const char *msg; /* NULL: "Expecting value" (StopIteration) */
    size_t pos;
    bool plain;      /* ValueError/RecursionError: no position suffix */
    int depth;
} jp;

static int j_err(jp *p, const char *msg, size_t pos)
{
    p->msg = msg;
    p->pos = pos;
    return -1;
}
static bool j_ws(uint32_t c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static bool j_digit(uint32_t c) { return c >= '0' && c <= '9'; }
static bool j_lit(const jp *p, size_t i, const char *z)
{
    size_t n = strlen(z);
    if (p->len - i < n) return false;
    for (size_t k = 0; k < n; k++)
        if (p->c[i + k] != (unsigned char)z[k]) return false;
    return true;
}

typedef struct { jv *v; size_t n, cap; } jvec;
static void jvec_push(jvec *a, const jv *x)
{
    if (a->n == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 8;
        jv *p = realloc(a->v, cap * sizeof *p);
        if (!p) out_of_memory();
        a->v = p;
        a->cap = cap;
    }
    a->v[a->n++] = *x;
}
static jv *jvec_take(jvec *a)
{
    jv *k = a->n ? xalloc(a->n * sizeof *k) : NULL;
    if (a->n) memcpy(k, a->v, a->n * sizeof *k);
    free(a->v);
    *a = (jvec){ 0 };
    return k;
}

static int j_value(jp *p, size_t i, jv *out, size_t *next);

static int j_hex4(const jp *p, size_t at, uint32_t *v)
{
    *v = 0;
    for (size_t k = 0; k < 4; k++) {
        uint32_t d = p->c[at + k];
        *v <<= 4;
        if (d >= '0' && d <= '9') *v |= d - '0';
        else if (d >= 'a' && d <= 'f') *v |= d - 'a' + 10;
        else if (d >= 'A' && d <= 'F') *v |= d - 'A' + 10;
        else return -1;
    }
    return 0;
}

static int j_string(jp *p, size_t end, jv *out, size_t *next)
{
    size_t begin = end - 1, len = p->len;
    buf b = { 0 };
    bool lone = false;
    for (;;) {
        size_t i = end;
        uint32_t c = 0;
        for (; i < len; i++) {
            c = p->c[i];
            if (c == '"' || c == '\\') break;
            if (c <= 0x1F) {
                buf_free(&b);
                return j_err(p, "Invalid control character at", i);
            }
        }
        if (i >= len) {
            buf_free(&b);
            return j_err(p, "Unterminated string starting at", begin);
        }
        for (size_t k = end; k < i; k++) u8_put(&b, p->c[k]);
        i++;
        if (c == '"') {
            end = i;
            break;
        }
        if (i == len) {
            buf_free(&b);
            return j_err(p, "Unterminated string starting at", begin);
        }
        c = p->c[i];
        if (c != 'u') {
            end = i + 1;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            default: c = 0;
            }
            if (!c) {
                buf_free(&b);
                return j_err(p, "Invalid \\escape", end - 2);
            }
        } else {
            i++;
            end = i + 4;
            if (end >= len) {
                buf_free(&b);
                return j_err(p, "Invalid \\uXXXX escape", i - 1);
            }
            if (j_hex4(p, i, &c)) {
                buf_free(&b);
                return j_err(p, "Invalid \\uXXXX escape", end - 5);
            }
            if (c >= 0xD800 && c <= 0xDBFF && end + 6 < len && p->c[end] == '\\' &&
                p->c[end + 1] == 'u') {
                uint32_t c2;
                size_t at = end + 2;
                end += 6;
                if (j_hex4(p, at, &c2)) {
                    buf_free(&b);
                    return j_err(p, "Invalid \\uXXXX escape", end - 5);
                }
                if (c2 >= 0xDC00 && c2 <= 0xDFFF) c = 0x10000 + ((c - 0xD800) << 10) + (c2 - 0xDC00);
                else end -= 6;
            }
            if (c >= 0xD800 && c <= 0xDFFF) {
                if (p->strict) {
                    buf_free(&b);
                    return j_err(p, "Lone surrogate", end);
                }
                lone = true;
            }
        }
        u8_put(&b, c);
    }
    sv s = buf_take(&b);
    if (s.n > UINT32_MAX) out_of_memory();
    *out = (jv){ .t = J_STR, .lone = lone, .n = (uint32_t)s.n, .s = s.p };
    *next = end;
    return 0;
}

static int j_number(jp *p, size_t start, jv *out, size_t *next)
{
    const uint32_t *c = p->c;
    size_t last = p->len - 1, i = start; /* CPython's end_idx */
    bool real = false;
    if (c[i] == '-') {
        i++;
        if (i > last) return j_err(p, NULL, start);
    }
    if (c[i] >= '1' && c[i] <= '9') {
        i++;
        while (i <= last && j_digit(c[i])) i++;
    } else if (c[i] == '0') {
        i++;
    } else {
        return j_err(p, NULL, start);
    }
    size_t digits = i - start - (c[start] == '-');
    if (i < last && c[i] == '.' && j_digit(c[i + 1])) {
        real = true;
        i += 2;
        while (i <= last && j_digit(c[i])) i++;
    }
    if (i < last && (c[i] == 'e' || c[i] == 'E')) {
        size_t e = i++;
        if (i < last && (c[i] == '-' || c[i] == '+')) i++;
        while (i <= last && j_digit(c[i])) i++;
        if (j_digit(c[i - 1])) real = true;
        else i = e;
    }
    if (!real && digits > 4300) {
        p->plain = true;
        return j_err(p, "Exceeds the limit (4300 digits) for integer string conversion", digits);
    }
    char *text = xalloc(i - start + 1);
    for (size_t k = start; k < i; k++) text[k - start] = (char)c[k];
    text[i - start] = 0;
    *out = (jv){ .t = real ? J_FLOAT : J_INT, .n = (uint32_t)(i - start), .s = text };
    *next = i;
    return 0;
}

static int j_array(jp *p, size_t i, jv *out, size_t *next)
{
    size_t last = p->len - 1;
    jvec items = { 0 };
    while (i <= last && j_ws(p->c[i])) i++;
    if (i > last || p->c[i] != ']') {
        for (;;) {
            jv v;
            size_t n;
            if (j_value(p, i, &v, &n)) {
                free(items.v);
                return -1;
            }
            jvec_push(&items, &v);
            i = n;
            while (i <= last && j_ws(p->c[i])) i++;
            if (i <= last && p->c[i] == ']') break;
            if (i > last || p->c[i] != ',') {
                free(items.v);
                return j_err(p, "Expecting ',' delimiter", i);
            }
            size_t comma = i++;
            while (i <= last && j_ws(p->c[i])) i++;
            if (i <= last && p->c[i] == ']') {
                free(items.v);
                return j_err(p, "Illegal trailing comma before end of array", comma);
            }
        }
    }
    size_t count = items.n;
    *out = (jv){ .t = J_ARR, .n = (uint32_t)count, .k = jvec_take(&items) };
    *next = i + 1;
    return 0;
}

static int j_object(jp *p, size_t i, jv *out, size_t *next)
{
    size_t last = p->len - 1;
    jvec pairs = { 0 };
    while (i <= last && j_ws(p->c[i])) i++;
    if (i > last || p->c[i] != '}') {
        for (;;) {
            jv key, value;
            size_t n;
            if (i > last || p->c[i] != '"') {
                free(pairs.v);
                return j_err(p, "Expecting property name enclosed in double quotes", i);
            }
            if (j_string(p, i + 1, &key, &n)) {
                free(pairs.v);
                return -1;
            }
            i = n;
            while (i <= last && j_ws(p->c[i])) i++;
            if (i > last || p->c[i] != ':') {
                free(pairs.v);
                return j_err(p, "Expecting ':' delimiter", i);
            }
            i++;
            while (i <= last && j_ws(p->c[i])) i++;
            if (j_value(p, i, &value, &n)) {
                free(pairs.v);
                return -1;
            }
            jvec_push(&pairs, &key);
            jvec_push(&pairs, &value);
            i = n;
            while (i <= last && j_ws(p->c[i])) i++;
            if (i <= last && p->c[i] == '}') break;
            if (i > last || p->c[i] != ',') {
                free(pairs.v);
                return j_err(p, "Expecting ',' delimiter", i);
            }
            size_t comma = i++;
            while (i <= last && j_ws(p->c[i])) i++;
            if (i <= last && p->c[i] == '}') {
                free(pairs.v);
                return j_err(p, "Illegal trailing comma before end of object", comma);
            }
        }
    }
    size_t count = pairs.n / 2;
    *out = (jv){ .t = J_OBJ, .n = (uint32_t)count, .k = jvec_take(&pairs) };
    *next = i + 1;
    return 0;
}

static int j_value(jp *p, size_t i, jv *out, size_t *next)
{
    if (i >= p->len) return j_err(p, NULL, i);
    uint32_t c = p->c[i];
    if (c == '"') return j_string(p, i + 1, out, next);
    if (c == '{' || c == '[') {
        if (p->depth >= JSON_DEPTH) {
            p->plain = true;
            return j_err(p, c == '{' ? "maximum recursion depth exceeded while decoding a JSON object from a unicode string"
                                     : "maximum recursion depth exceeded while decoding a JSON array from a unicode string", i);
        }
        p->depth++;
        int rc = c == '{' ? j_object(p, i + 1, out, next) : j_array(p, i + 1, out, next);
        p->depth--;
        return rc;
    }
    static const struct { const char *text; uint8_t type; bool loose; } words[] = {
        { "null", J_NULL, false }, { "true", J_TRUE, false }, { "false", J_FALSE, false },
        { "NaN", J_NAN, true }, { "Infinity", J_INF, true }, { "-Infinity", J_NINF, true },
    };
    for (size_t w = 0; w < sizeof words / sizeof *words; w++) {
        if ((unsigned char)words[w].text[0] != c) continue;
        size_t n = strlen(words[w].text);
        /* CPython requires idx + len - 1 < length, i.e. the whole word present */
        if (j_lit(p, i, words[w].text) && (!words[w].loose || !p->strict)) {
            *out = (jv){ .t = words[w].type };
            *next = i + n;
            return 0;
        }
        if (words[w].type != J_NINF) return j_err(p, NULL, i);
    }
    return j_number(p, i, out, next);
}

/* json.loads(text) for well-formed UTF-8 text; g_err gets the JSONDecodeError text. */
static int json_parse(sv text, bool strict, jv *out)
{
    size_t len = 0;
    for (size_t i = 0; i < text.n; i++) len += ((unsigned char)text.p[i] & 0xC0) != 0x80;
    uint32_t *c = malloc((len + 1) * sizeof *c);
    if (!c) out_of_memory();
    size_t k = 0;
    for (size_t i = 0; i < text.n;) c[k++] = u8_get(text.p, text.n, &i);
    jp p = { .c = c, .len = len, .strict = strict };
    int rc;
    if (!strict && len && c[0] == 0xFEFF) {
        rc = j_err(&p, "Unexpected UTF-8 BOM (decode using utf-8-sig)", 0);
    } else {
        size_t i = 0, next = 0;
        while (i < len && j_ws(c[i])) i++;
        rc = j_value(&p, i, out, &next);
        if (!rc) {
            while (next < len && j_ws(c[next])) next++;
            if (next != len) rc = j_err(&p, "Extra data", next);
        }
    }
    if (rc) {
        if (p.plain && p.msg && !strncmp(p.msg, "Exceeds", 7)) {
            fail("%s: value has %zu digits; use sys.set_int_max_str_digits() to increase the limit",
                 p.msg, p.pos);
        } else if (p.plain) {
            fail("%s", p.msg);
        } else {
            size_t line = 1, nl = SIZE_MAX;
            for (size_t i = 0; i < p.pos && i < len; i++)
                if (c[i] == '\n') {
                    line++;
                    nl = i;
                }
            size_t column = nl == SIZE_MAX ? p.pos + 1 : p.pos - nl;
            fail("%s: line %zu column %zu (char %zu)", p.msg ? p.msg : "Expecting value", line,
                 column, p.pos);
        }
    }
    explicit_bzero(c, (len + 1) * sizeof *c);
    free(c);
    return rc;
}

/* obj.get(key): duplicates resolve to the last value, as in a Python dict. */
static const jv *jget(const jv *o, const char *key)
{
    if (!o || o->t != J_OBJ) return NULL;
    size_t n = strlen(key);
    for (size_t i = o->n; i-- > 0;)
        if (o->k[2 * i].n == n && !memcmp(o->k[2 * i].s, key, n)) return &o->k[2 * i + 1];
    return NULL;
}

static bool jtruthy(const jv *v)
{
    switch (v->t) {
    case J_NULL: case J_FALSE: return false;
    case J_TRUE: case J_NAN: case J_INF: case J_NINF: return true;
    case J_INT: return strspn(v->s + (v->s[0] == '-'), "0") != strlen(v->s + (v->s[0] == '-'));
    case J_FLOAT: return strtod(v->s, NULL) != 0;
    default: return v->n > 0;
    }
}

/* repr(float): shortest round-trip digits, CPython's 'r' layout. */
static void py_float(buf *b, double x)
{
    if (isnan(x)) {
        buf_puts(b, "nan");
        return;
    }
    if (isinf(x)) {
        buf_puts(b, x < 0 ? "-inf" : "inf");
        return;
    }
    char s[48], digits[24];
    for (int prec = 0; prec < 17; prec++) {
        snprintf(s, sizeof s, "%.*e", prec, x);
        if (strtod(s, NULL) == x) break;
    }
    const char *q = s;
    if (*q == '-') {
        buf_putc(b, '-');
        q++;
    }
    size_t nd = 0;
    for (; *q && *q != 'e'; q++)
        if (*q != '.' && nd < sizeof digits) digits[nd++] = *q;
    int exp = *q ? atoi(q + 1) : 0;
    while (nd > 1 && digits[nd - 1] == '0') nd--;
    if (exp >= -4 && exp < 16) {
        if (exp < 0) {
            buf_puts(b, "0.");
            for (int z = -1; z > exp; z--) buf_putc(b, '0');
            buf_put(b, digits, nd);
        } else {
            for (int i = 0; i <= exp; i++) buf_putc(b, (size_t)i < nd ? digits[i] : '0');
            buf_putc(b, '.');
            if ((size_t)exp + 1 < nd) buf_put(b, digits + exp + 1, nd - (size_t)exp - 1);
            else buf_putc(b, '0');
        }
    } else {
        buf_putc(b, digits[0]);
        if (nd > 1) {
            buf_putc(b, '.');
            buf_put(b, digits + 1, nd - 1);
        }
        buf_printf(b, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
    }
}

/* str(value) of a decoded JSON value (repr for nested values). */
static void py_json_str(buf *b, const jv *v, bool nested)
{
    switch (v->t) {
    case J_NULL: buf_puts(b, "None"); return;
    case J_FALSE: buf_puts(b, "False"); return;
    case J_TRUE: buf_puts(b, "True"); return;
    case J_NAN: buf_puts(b, "nan"); return;
    case J_INF: buf_puts(b, "inf"); return;
    case J_NINF: buf_puts(b, "-inf"); return;
    case J_INT: /* JSON integers are canonical except "-0" */
        buf_puts(b, jtruthy(v) ? v->s : "0");
        return;
    case J_FLOAT: py_float(b, strtod(v->s, NULL)); return;
    case J_STR:
        if (nested) py_repr(b, (sv){ v->s, v->n });
        else buf_put(b, v->s, v->n);
        return;
    case J_ARR:
        buf_putc(b, '[');
        for (size_t i = 0; i < v->n; i++) {
            if (i) buf_puts(b, ", ");
            py_json_str(b, &v->k[i], true);
        }
        buf_putc(b, ']');
        return;
    default: { /* dict: each key once, at its first position, with its last value */
        bool first = true;
        buf_putc(b, '{');
        for (size_t i = 0; i < v->n; i++) {
            const jv *key = &v->k[2 * i];
            bool seen = false;
            for (size_t j = 0; j < i && !seen; j++)
                seen = v->k[2 * j].n == key->n && !memcmp(v->k[2 * j].s, key->s, key->n);
            if (seen) continue;
            size_t last = i;
            for (size_t j = i + 1; j < v->n; j++)
                if (v->k[2 * j].n == key->n && !memcmp(v->k[2 * j].s, key->s, key->n)) last = j;
            if (!first) buf_puts(b, ", ");
            first = false;
            py_repr(b, (sv){ key->s, key->n });
            buf_puts(b, ": ");
            py_json_str(b, &v->k[2 * last + 1], true);
        }
        buf_putc(b, '}');
        return;
    }
    }
}

static const char *py_type(const jv *v)
{
    switch (v->t) {
    case J_NULL: return "NoneType";
    case J_FALSE: case J_TRUE: return "bool";
    case J_INT: return "int";
    case J_FLOAT: case J_NAN: case J_INF: case J_NINF: return "float";
    case J_STR: return "str";
    case J_ARR: return "list";
    default: return "dict";
    }
}

/* ------------------------------------------------------------------------- helper programs */

static int os_error(int code, const char *filename)
{
    buf b = { 0 };
    buf_printf(&b, "[Errno %d] %s", code, strerror(code));
    if (filename) {
        buf_puts(&b, ": ");
        py_repr(&b, svz(filename));
    }
    g_err = buf_take(&b);
    return -1;
}

/* Keeps descriptors 0-2 free for dup2 even if this process was started without them. */
static int fd_high(int fd)
{
    if (fd < 0 || fd > 2) return fd;
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return high;
}

/* {**os.environ, 'LC_ALL': 'C'} in the same order Python builds it. */
static char **env_lc_all_c(void)
{
    size_t n = 0;
    while (environ[n]) n++;
    char **env = xalloc((n + 2) * sizeof *env);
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

/* subprocess.Popen: close_fds, SIGPIPE/SIGXFSZ restored, stdin inherited unless in >= 0. */
static int spawn(const char *const argv[], char *const envp[], int in, int out, int err, pid_t *pid)
{
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t at;
    sigset_t defaults;
    posix_spawn_file_actions_init(&fa);
    posix_spawnattr_init(&at);
    if (in >= 0) posix_spawn_file_actions_adddup2(&fa, in, STDIN_FILENO);
    if (out >= 0) posix_spawn_file_actions_adddup2(&fa, out, STDOUT_FILENO);
    if (err >= 0) posix_spawn_file_actions_adddup2(&fa, err, STDERR_FILENO);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGPIPE);
    sigaddset(&defaults, SIGXFSZ);
    posix_spawnattr_setsigdefault(&at, &defaults);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF);
    int e = posix_spawnp(pid, argv[0], &fa, &at, (char *const *)argv, envp);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    return e ? os_error(e, argv[0]) : 0;
}

/* Popen.wait(timeout) for a child that may already be gone; false on timeout. */
static bool wait_child(pid_t pid, double deadline, int *status)
{
    int pidfd = (int)syscall(SYS_pidfd_open, pid, 0);
    bool done = false;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) {
            if (r < 0) *status = 0; /* reaped elsewhere: CPython reports returncode 0 */
            done = true;
            break;
        }
        int ms = ms_left(deadline);
        if (!ms) break;
        if (pidfd >= 0) {
            struct pollfd p = { pidfd, POLLIN, 0 };
            poll(&p, 1, ms);
        } else {
            sleep_real(ms < 50 ? ms / 1000.0 : 0.05);
        }
    }
    if (pidfd >= 0) close(pidfd);
    return done;
}

static int fail_timeout(const char *const argv[], int timeout)
{
    buf b = { 0 };
    buf_puts(&b, "Command '");
    py_argv(&b, argv);
    buf_printf(&b, "' timed out after %d seconds", timeout);
    g_err = buf_take(&b);
    return -1;
}

/* Text mode output: decode strictly, then translate \r\n and \r to \n. */
static int py_text(sv raw, sv *out)
{
    if (u8_check(raw)) return -1;
    char *t = xalloc(raw.n + 1);
    size_t n = 0;
    for (size_t i = 0; i < raw.n; i++) {
        if (raw.p[i] == '\r') {
            t[n++] = '\n';
            if (i + 1 < raw.n && raw.p[i + 1] == '\n') i++;
        } else {
            t[n++] = raw.p[i];
        }
    }
    t[n] = 0;
    *out = (sv){ t, n };
    return 0;
}

typedef struct { int code; sv out, err; } completed;

/* subprocess.run(argv, text=True, capture_output=True, timeout=timeout, env=LC_ALL=C) */
static int py_run_in(const char *const argv[], int timeout, int in, completed *r);
static int py_run(const char *const argv[], int timeout, completed *r) { return py_run_in(argv, timeout, -1, r); }
/* in: the child's stdin, or -1 to inherit it as before */
static int py_run_in(const char *const argv[], int timeout, int in, completed *r)
{
    int po[2], pe[2];
    if (pipe2(po, O_CLOEXEC)) return os_error(errno, NULL);
    if (pipe2(pe, O_CLOEXEC)) {
        int e = errno;
        close(po[0]);
        close(po[1]);
        return os_error(e, NULL);
    }
    for (int i = 0; i < 2; i++) {
        po[i] = fd_high(po[i]);
        pe[i] = fd_high(pe[i]);
    }
    pid_t pid;
    if (spawn(argv, env_lc_all_c(), in, po[1], pe[1], &pid)) {
        close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
        return -1;
    }
    close(po[1]);
    close(pe[1]);
    double deadline = monotonic_real() + timeout;
    buf data[2] = { { 0 }, { 0 } };
    struct pollfd fds[2] = { { po[0], POLLIN, 0 }, { pe[0], POLLIN, 0 } };
    bool expired = false;
    char chunk[32768];
    while (fds[0].fd >= 0 || fds[1].fd >= 0) {
        int ms = ms_left(deadline);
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
                size_t room = CAPTURE_LIMIT - data[i].n;
                buf_put(&data[i], chunk, (size_t)n < room ? (size_t)n : room);
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                close(fds[i].fd);
                fds[i].fd = -1;
            }
        }
    }
    int status = 0;
    if (expired || !wait_child(pid, deadline, &status)) {
        kill(pid, SIGKILL);
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        for (int i = 0; i < 2; i++) {
            if (fds[i].fd >= 0) close(fds[i].fd);
            buf_free(&data[i]);
        }
        return fail_timeout(argv, timeout);
    }
    r->code = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : 0;
    sv out = buf_take(&data[0]), err = buf_take(&data[1]);
    return py_text(out, &r->out) || py_text(err, &r->err) ? -1 : 0;
}

/* panels.py checked(): stdout, or RuntimeError(stderr.strip() or 'Action failed'). */
static int checked_real(const char *const argv[], int timeout, sv *out)
{
    completed r;
    if (py_run(argv, timeout, &r)) return -1;
    if (r.code) {
        sv e = py_strip(r.err);
        return e.n ? fail_sv(e) : fail("Action failed");
    }
    if (out) *out = r.out;
    return 0;
}

/* checked() with input on stdin (a short text: it fits the pipe before the child starts). */
static int checked_input_real(const char *const argv[], int timeout, sv input, sv *out)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return os_error(errno, NULL);
    bool written = input.n < 4096 && write(p[1], input.p, input.n) == (ssize_t)input.n;
    close(p[1]);
    if (!written) {
        close(p[0]);
        return fail("Action failed");
    }
    int in = fd_high(p[0]);
    completed r;
    int rc = py_run_in(argv, timeout, in, &r);
    close(in);
    if (rc) return -1;
    if (r.code) {
        sv e = py_strip(r.err);
        return e.n ? fail_sv(e) : fail("Action failed");
    }
    if (out) *out = r.out;
    return 0;
}

/* The pairing agent: Popen(argv, stdin/stdout/stderr=DEVNULL) with Python's poll/wait. */
static bool agent_reaped;
static int agent_spawn_real(const char *const argv[], pid_t *pid)
{
    int null = fd_high(open("/dev/null", O_RDWR | O_CLOEXEC));
    if (null < 0) return os_error(errno, "/dev/null");
    agent_reaped = false;
    int rc = spawn(argv, environ, null, null, null, pid);
    close(null);
    return rc;
}
static bool agent_running_real(pid_t pid)
{
    int status;
    if (agent_reaped) return false;
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid || (r < 0 && errno == ECHILD)) agent_reaped = true;
    return !agent_reaped;
}
static void agent_signal_real(pid_t pid, int sig)
{
    if (agent_running_real(pid)) kill(pid, sig);
}
static bool agent_wait_real(pid_t pid, double timeout)
{
    double deadline = monotonic_real() + timeout, delay = 0.0005;
    while (agent_running_real(pid)) {
        double left = deadline - monotonic_real();
        if (left <= 0) return false;
        delay = delay * 2 < 0.05 ? delay * 2 : 0.05;
        sleep_real(delay < left ? delay : left);
    }
    return true;
}

/* ------------------------------------------------------------------------------------ D-Bus */

enum { DB_CALL = 1, DB_RETURN = 2, DB_ERROR = 3 };
/* How an error reply reads: Gio.DBusConnection's GError, or libnm's (NetworkManager error names
 * registered) with the remote name stripped, or not stripped as for the Wi-Fi P2P find calls. */
enum { MODE_GIO, MODE_NM, MODE_NM_UNSTRIPPED };
enum { BUS_OK, BUS_TIMEOUT, BUS_CLOSED };

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define HOST_BE true
#define HOST_MARK 'B'
#else
#define HOST_BE false
#define HOST_MARK 'l'
#endif

/* A parsed value. Fixed-size numeric arrays stay raw bytes (host order). */
typedef struct dv dv;
struct dv {
    const char *sig;    /* this value's complete type, not NUL-terminated */
    uint8_t siglen, raw;
    uint32_t n;         /* children, string bytes or raw array bytes */
    union { uint64_t u; int64_t i; double d; const char *s; unsigned char *b; dv *k; } v;
};

typedef struct {
    unsigned char *data;
    size_t len, body, body_len;
    bool be;
    uint8_t type;
    uint32_t serial, reply_serial;
    const char *path, *iface, *member, *error, *sig;
} msg;

typedef struct { unsigned char *m; size_t pos, end; bool be; } rd;

static struct { int fd; uint32_t serial; buf in; } bus = { .fd = -1 };
static const char *g_dbus_error; /* name of the last remote error */

static size_t db_align(char t)
{
    switch (t) {
    case 'y': case 'g': case 'v': return 1;
    case 'n': case 'q': return 2;
    case 'x': case 't': case 'd': case '(': case '{': return 8;
    default: return 4;
    }
}
static size_t db_fixed(char t)
{
    switch (t) {
    case 'y': return 1;
    case 'n': case 'q': return 2;
    case 'i': case 'u': return 4;
    case 'x': case 't': case 'd': return 8;
    default: return 0;
    }
}

/* Length of the complete type starting at s, 0 if invalid (spec nesting limits). */
static size_t sig_type(const char *s, size_t n, int arrays, int structs)
{
    if (!n) return 0;
    switch (s[0]) {
    case 'y': case 'b': case 'n': case 'q': case 'i': case 'u': case 'x': case 't': case 'd':
    case 'h': case 's': case 'o': case 'g': case 'v':
        return 1;
    case 'a': {
        if (arrays >= 32) return 0;
        if (n >= 2 && s[1] == '{') {
            if (structs >= 32 || n < 5 || !strchr("ybnqiuxtdhsog", s[2])) return 0;
            size_t v = sig_type(s + 3, n - 3, arrays + 1, structs + 1);
            if (!v || 3 + v >= n || s[3 + v] != '}') return 0;
            return v + 4;
        }
        size_t e = sig_type(s + 1, n - 1, arrays + 1, structs);
        return e ? e + 1 : 0;
    }
    case '(': {
        if (structs >= 32 || n < 2 || s[1] == ')') return 0;
        size_t i = 1;
        while (i < n && s[i] != ')') {
            size_t f = sig_type(s + i, n - i, arrays, structs + 1);
            if (!f) return 0;
            i += f;
        }
        return i < n ? i + 1 : 0;
    }
    default:
        return 0;
    }
}

static uint16_t ld16(const unsigned char *p, bool be)
{
    return be ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]);
}
static uint32_t ld32(const unsigned char *p, bool be)
{
    return be ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
              : (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}
static uint64_t ld64(const unsigned char *p, bool be)
{
    uint64_t a = ld32(p, be), b = ld32(p + 4, be);
    return be ? a << 32 | b : b << 32 | a;
}

static bool rd_pad(rd *r, size_t a)
{
    size_t q = (r->pos + a - 1) & ~(a - 1);
    if (q > r->end) return false;
    r->pos = q;
    return true;
}

static int dv_read(rd *r, const char *sig, size_t len, dv *o, int depth)
{
    memset(o, 0, sizeof *o);
    o->sig = sig;
    o->siglen = (uint8_t)len;
    if (depth > 64) return -1;
    char t = sig[0];
    if (!rd_pad(r, db_align(t))) return -1;
    unsigned char *p = r->m + r->pos;
    size_t left = r->end - r->pos;
    switch (t) {
    case 'y':
        if (left < 1) return -1;
        o->v.u = p[0];
        r->pos += 1;
        return 0;
    case 'n': case 'q':
        if (left < 2) return -1;
        if (t == 'n') o->v.i = (int16_t)ld16(p, r->be);
        else o->v.u = ld16(p, r->be);
        r->pos += 2;
        return 0;
    case 'b': case 'i': case 'u': case 'h': {
        if (left < 4) return -1;
        uint32_t x = ld32(p, r->be);
        if (t == 'b' && x > 1) return -1;
        if (t == 'i') o->v.i = (int32_t)x;
        else o->v.u = x;
        r->pos += 4;
        return 0;
    }
    case 'x': case 't': case 'd': {
        if (left < 8) return -1;
        uint64_t x = ld64(p, r->be);
        if (t == 'x') o->v.i = (int64_t)x;
        else if (t == 'd') memcpy(&o->v.d, &x, sizeof x);
        else o->v.u = x;
        r->pos += 8;
        return 0;
    }
    case 's': case 'o': {
        if (left < 5) return -1;
        uint32_t n = ld32(p, r->be);
        if ((size_t)n > left - 5) return -1;
        const char *s = (const char *)p + 4;
        if (s[n] || memchr(s, 0, n) || (t == 's' && !u8_valid(s, n))) return -1;
        o->v.s = s;
        o->n = n;
        r->pos += (size_t)n + 5;
        return 0;
    }
    case 'g': case 'v': {
        if (left < 2) return -1;
        size_t n = p[0];
        if (n > left - 2) return -1;
        const char *s = (const char *)p + 1;
        if (s[n] || memchr(s, 0, n)) return -1;
        r->pos += n + 2;
        if (t == 'g') {
            for (size_t i = 0; i < n;) {
                size_t k = sig_type(s + i, n - i, 0, 0);
                if (!k) return -1;
                i += k;
            }
            o->v.s = s;
            o->n = (uint32_t)n;
            return 0;
        }
        if (!n || sig_type(s, n, 0, 0) != n) return -1;
        o->n = 1;
        o->v.k = xalloc(sizeof(dv));
        return dv_read(r, s, n, o->v.k, depth + 1);
    }
    case 'a': {
        if (left < 4) return -1;
        uint32_t n = ld32(p, r->be);
        const char *es = sig + 1;
        size_t el = len - 1;
        r->pos += 4;
        if (n > (64u << 20) || !rd_pad(r, db_align(es[0])) || n > r->end - r->pos) return -1;
        size_t stop = r->pos + n, fixed = el == 1 ? db_fixed(es[0]) : 0;
        if (fixed) {
            if (n % fixed) return -1;
            o->raw = 1;
            o->n = n;
            o->v.b = r->m + r->pos;
            if (r->be != HOST_BE && fixed > 1)
                for (size_t i = 0; i < n; i += fixed)
                    for (size_t a = 0, z = fixed - 1; a < z; a++, z--) {
                        unsigned char tmp = o->v.b[i + a];
                        o->v.b[i + a] = o->v.b[i + z];
                        o->v.b[i + z] = tmp;
                    }
            r->pos = stop;
            return 0;
        }
        size_t end = r->end, count = 0, cap = 0;
        dv *items = NULL;
        int rc = 0;
        r->end = stop;
        while (r->pos < stop) {
            if (count == cap) {
                cap = cap ? cap * 2 : 8;
                dv *grown = realloc(items, cap * sizeof *items);
                if (!grown) out_of_memory();
                items = grown;
            }
            if (dv_read(r, es, el, &items[count], depth + 1)) {
                rc = -1;
                break;
            }
            count++;
        }
        r->end = end;
        if (!rc) {
            o->n = (uint32_t)count;
            o->v.k = count ? xalloc(count * sizeof *items) : NULL;
            if (count) memcpy(o->v.k, items, count * sizeof *items);
        }
        free(items);
        return rc;
    }
    case '(': case '{': {
        size_t fields = 0;
        for (size_t i = 1; i + 1 < len; i += sig_type(sig + i, len - 1 - i, 0, 0)) fields++;
        o->n = (uint32_t)fields;
        o->v.k = xalloc(fields * sizeof(dv));
        for (size_t f = 0, i = 1; f < fields; f++) {
            size_t k = sig_type(sig + i, len - 1 - i, 0, 0);
            if (dv_read(r, sig + i, k, &o->v.k[f], depth + 1)) return -1;
            i += k;
        }
        return 0;
    }
    default:
        return -1;
    }
}

static int msg_parse(unsigned char *data, size_t len, msg *m)
{
    memset(m, 0, sizeof *m);
    m->data = data;
    m->len = len;
    m->be = data[0] == 'B';
    m->type = data[1];
    m->body_len = ld32(data + 4, m->be);
    m->serial = ld32(data + 8, m->be);
    m->sig = "";
    rd r = { data, 12, len, m->be };
    dv fields;
    if (dv_read(&r, "a(yv)", 5, &fields, 0) || !rd_pad(&r, 8)) return -1;
    m->body = r.pos;
    if (m->body + m->body_len != len) return -1;
    for (size_t i = 0; i < fields.n; i++) {
        uint64_t code = fields.v.k[i].v.k[0].v.u;
        const dv *value = fields.v.k[i].v.k[1].v.k;
        char t = value->siglen == 1 ? value->sig[0] : 0;
        if (code == 1 && t == 'o') m->path = value->v.s;
        else if (code == 2 && t == 's') m->iface = value->v.s;
        else if (code == 3 && t == 's') m->member = value->v.s;
        else if (code == 4 && t == 's') m->error = value->v.s;
        else if (code == 5 && t == 'u') m->reply_serial = (uint32_t)value->v.u;
        else if (code == 8 && t == 'g') m->sig = value->v.s;
    }
    return 0;
}

/* The message body as a node with one child per argument. */
static int msg_body(const msg *m, dv *out)
{
    size_t len = strlen(m->sig), count = 0;
    for (size_t i = 0; i < len; count++) {
        size_t k = sig_type(m->sig + i, len - i, 0, 0);
        if (!k) return -1;
        i += k;
    }
    memset(out, 0, sizeof *out);
    out->sig = m->sig;
    out->siglen = (uint8_t)len;
    out->n = (uint32_t)count;
    out->v.k = count ? xalloc(count * sizeof(dv)) : NULL;
    rd r = { m->data, m->body, m->body + m->body_len, m->be };
    for (size_t f = 0, i = 0; f < count; f++) {
        size_t k = sig_type(m->sig + i, len - i, 0, 0);
        if (dv_read(&r, m->sig + i, k, &out->v.k[f], 0)) return -1;
        i += k;
    }
    return r.pos == r.end ? 0 : -1;
}

/* Writers: native byte order, alignment relative to the buffer start. */
static void w_pad(buf *w, size_t a)
{
    static const char zero[8];
    buf_put(w, zero, (a - w->n % a) % a);
}
static void w_u8(buf *w, uint8_t x) { buf_put(w, &x, 1); }
static void w_u16(buf *w, uint16_t x) { w_pad(w, 2); buf_put(w, &x, 2); }
static void w_u32(buf *w, uint32_t x) { w_pad(w, 4); buf_put(w, &x, 4); }
static void w_u64(buf *w, uint64_t x) { w_pad(w, 8); buf_put(w, &x, 8); }
static void w_str(buf *w, const char *s, size_t n)
{
    w_u32(w, (uint32_t)n);
    buf_put(w, s, n);
    w_u8(w, 0);
}
static void w_strz(buf *w, const char *s) { w_str(w, s, strlen(s)); }
static void w_sig(buf *w, const char *s, size_t n)
{
    w_u8(w, (uint8_t)n);
    buf_put(w, s, n);
    w_u8(w, 0);
}
static size_t w_open(buf *w, char elem)
{
    w_u32(w, 0);
    size_t at = w->n - 4;
    w_pad(w, db_align(elem));
    return at;
}
static void w_close(buf *w, size_t at, char elem)
{
    size_t a = db_align(elem), start = (at + 4 + a - 1) & ~(a - 1);
    uint32_t n = (uint32_t)(w->n - start);
    memcpy(w->p + at, &n, 4);
}
static void w_value(buf *w, const dv *v)
{
    switch (v->sig[0]) {
    case 'y': w_u8(w, (uint8_t)v->v.u); return;
    case 'n': case 'q': w_u16(w, (uint16_t)v->v.u); return;
    case 'b': case 'u': case 'h': case 'i': w_u32(w, (uint32_t)v->v.u); return;
    case 'x': case 't': w_u64(w, v->v.u); return;
    case 'd': {
        uint64_t x;
        memcpy(&x, &v->v.d, sizeof x);
        w_u64(w, x);
        return;
    }
    case 's': case 'o': w_str(w, v->v.s, v->n); return;
    case 'g': w_sig(w, v->v.s, v->n); return;
    case 'v':
        w_sig(w, v->v.k->sig, v->v.k->siglen);
        w_value(w, v->v.k);
        return;
    case 'a': {
        size_t at = w_open(w, v->sig[1]);
        if (v->raw) buf_put(w, v->v.b, v->n);
        else
            for (size_t i = 0; i < v->n; i++) w_value(w, &v->v.k[i]);
        w_close(w, at, v->sig[1]);
        return;
    }
    default:
        w_pad(w, 8);
        for (size_t i = 0; i < v->n; i++) w_value(w, &v->v.k[i]);
        return;
    }
}
/* Dictionary entries {sv} with a value of the given type. */
static void w_key(buf *w, const char *key, const char *type)
{
    w_pad(w, 8);
    w_strz(w, key);
    w_sig(w, type, strlen(type));
}
static void w_entry_s(buf *w, const char *key, const char *value, size_t n)
{
    w_key(w, key, "s");
    w_str(w, value, n);
}
static void w_entry_b(buf *w, const char *key, bool value)
{
    w_key(w, key, "b");
    w_u32(w, value);
}
static void w_entry_i(buf *w, const char *key, int32_t value)
{
    w_key(w, key, "i");
    w_u32(w, (uint32_t)value);
}
static void w_entry_x(buf *w, const char *key, int64_t value)
{
    w_key(w, key, "x");
    w_u64(w, (uint64_t)value);
}
static void w_entry_ay(buf *w, const char *key, const char *bytes, size_t n)
{
    w_key(w, key, "ay");
    size_t at = w_open(w, 'y');
    buf_put(w, bytes, n);
    w_close(w, at, 'y');
}
static void w_entry_empty_as(buf *w, const char *key)
{
    w_key(w, key, "as");
    w_close(w, w_open(w, 's'), 's');
}
static size_t w_section(buf *w, const char *name)
{
    w_pad(w, 8);
    w_strz(w, name);
    return w_open(w, '{');
}

static void bus_close(void)
{
    if (bus.fd >= 0) close(bus.fd);
    bus.fd = -1;
    bus.in.n = 0;
}

static int bus_send(const char *p, size_t n, double deadline)
{
    size_t off = 0;
    while (off < n) {
        ssize_t k = send(bus.fd, p + off, n - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (k > 0) {
            off += (size_t)k;
        } else if (k < 0 && errno == EINTR) {
            continue;
        } else if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int ms = ms_left(deadline);
            if (!ms) return BUS_TIMEOUT;
            struct pollfd q = { bus.fd, POLLOUT, 0 };
            if (poll(&q, 1, ms) < 0 && errno != EINTR) return BUS_CLOSED;
        } else {
            return BUS_CLOSED;
        }
    }
    return BUS_OK;
}

/* Reads more bytes into the receive buffer before the deadline. */
static int bus_fill(double deadline)
{
    buf_grow(&bus.in, 4096);
    for (;;) {
        int ms = ms_left(deadline);
        if (!ms) return BUS_TIMEOUT;
        struct pollfd q = { bus.fd, POLLIN, 0 };
        int k = poll(&q, 1, ms);
        if (k < 0 && errno != EINTR) return BUS_CLOSED;
        if (k <= 0) continue;
        ssize_t n = recv(bus.fd, bus.in.p + bus.in.n, bus.in.cap - bus.in.n, MSG_DONTWAIT);
        if (n > 0) {
            bus.in.n += (size_t)n;
            return BUS_OK;
        }
        if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) return BUS_CLOSED;
    }
}

static int bus_recv(double deadline, msg *m)
{
    for (;;) {
        if (bus.in.n >= 16) {
            const unsigned char *h = (const unsigned char *)bus.in.p;
            if ((h[0] != 'l' && h[0] != 'B') || h[3] != 1) return BUS_CLOSED;
            bool be = h[0] == 'B';
            size_t body = ld32(h + 4, be), fields = ld32(h + 12, be);
            if (body > MESSAGE_LIMIT || fields > MESSAGE_LIMIT) return BUS_CLOSED;
            size_t total = ((16 + fields + 7) & ~(size_t)7) + body;
            if (total > MESSAGE_LIMIT) return BUS_CLOSED;
            if (bus.in.n >= total) {
                unsigned char *data = xalloc(total);
                memcpy(data, bus.in.p, total);
                memmove(bus.in.p, bus.in.p + total, bus.in.n - total);
                bus.in.n -= total;
                return msg_parse(data, total, m) ? BUS_CLOSED : BUS_OK;
            }
            buf_grow(&bus.in, total - bus.in.n);
        }
        int st = bus_fill(deadline);
        if (st) return st;
    }
}

static int gio_code(int e)
{
    switch (e) {
    case ENOENT: return 1;
    case ENOTDIR: return 4;
    case ELOOP: return 7;
    case ENAMETOOLONG: return 9;
    case EINVAL: return 13;
    case EACCES: case EPERM: return 14;
    case ETIMEDOUT: return 24;
    case EAGAIN: return 27;
    case ECONNREFUSED: return 39;
    default: return 0;
    }
}

static int fail_closed(void)
{
    bus_close();
    return fail("g-io-error-quark: The connection is closed (18)");
}

static uint32_t bus_message(buf *m, const char *dest, const char *path, const char *iface,
                            const char *member, const char *sig, const buf *body, uint8_t flags)
{
    static const struct { uint8_t code; char type; } layout[] = {
        { 1, 'o' }, { 2, 's' }, { 3, 's' }, { 6, 's' }, { 8, 'g' } };
    const char *values[] = { path, iface, member, dest, sig && *sig ? sig : NULL };
    uint32_t serial = ++bus.serial;
    w_u8(m, HOST_MARK);
    w_u8(m, DB_CALL);
    w_u8(m, flags);
    w_u8(m, 1);
    w_u32(m, body ? (uint32_t)body->n : 0);
    w_u32(m, serial);
    size_t at = w_open(m, '(');
    for (size_t i = 0; i < 5; i++) {
        if (!values[i]) continue;
        char type[1] = { layout[i].type };
        w_pad(m, 8);
        w_u8(m, layout[i].code);
        w_sig(m, type, 1);
        if (layout[i].type == 'g') w_sig(m, values[i], strlen(values[i]));
        else w_strz(m, values[i]);
    }
    w_close(m, at, '(');
    w_pad(m, 8);
    if (body) buf_put(m, body->p, body->n);
    return serial;
}

/* Connects like g_bus_get_sync(G_BUS_TYPE_SYSTEM): EXTERNAL auth, then Hello. */
static int bus_open(void)
{
    if (bus.fd >= 0) return 0;
    const char *address = getenv("DBUS_SYSTEM_BUS_ADDRESS");
    if (!address || !*address) address = "unix:path=/var/run/dbus/system_bus_socket";
    double deadline = monotonic_real() + 25.0;
    int last = ENOENT;
    bool tried = false;
    for (const char *entry = address; *entry && bus.fd < 0;) {
        size_t len = strcspn(entry, ";");
        sv e = { entry, len };
        entry += len + (entry[len] == ';');
        if (!svpre(e, "unix:")) continue;
        struct sockaddr_un sa = { .sun_family = AF_UNIX };
        size_t salen = 0;
        for (size_t i = 5; i < e.n;) {
            size_t k = i;
            while (k < e.n && e.p[k] != ',') k++;
            sv kv = { e.p + i, k - i };
            i = k + 1;
            bool abstract = svpre(kv, "abstract=");
            if (!abstract && !svpre(kv, "path=")) continue;
            size_t off = abstract ? 9 : 5, n = abstract ? 1 : 0;
            for (size_t j = off; j < kv.n && n < sizeof sa.sun_path - 1; j++) {
                char c = kv.p[j];
                if (c == '%' && j + 2 < kv.n) {
                    char hex[3] = { kv.p[j + 1], kv.p[j + 2], 0 };
                    c = (char)strtol(hex, NULL, 16);
                    j += 2;
                }
                sa.sun_path[n++] = c;
            }
            salen = offsetof(struct sockaddr_un, sun_path) + n + !abstract;
        }
        if (!salen) continue;
        tried = true;
        int fd = fd_high(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (fd < 0) {
            last = errno;
            continue;
        }
        if (connect(fd, (struct sockaddr *)&sa, (socklen_t)salen) == 0) {
            bus.fd = fd;
        } else {
            last = errno;
            close(fd);
        }
    }
    if (bus.fd < 0) {
        if (!tried)
            return fail("g-io-error-quark: Unknown or unsupported transport “%.*s” for address “%s” (13)",
                        (int)strcspn(address, ":"), address, address);
        return fail("g-io-error-quark: Could not connect: %s (%d)", strerror(last), gio_code(last));
    }
    char hello[96];
    int n = snprintf(hello, sizeof hello, "%cAUTH EXTERNAL ", 0);
    char uid[16];
    snprintf(uid, sizeof uid, "%u", (unsigned)geteuid());
    for (const char *c = uid; *c; c++) n += snprintf(hello + n, sizeof hello - (size_t)n, "%02x", (unsigned char)*c);
    n += snprintf(hello + n, sizeof hello - (size_t)n, "\r\n");
    if (bus_send(hello, (size_t)n, deadline)) return fail_closed();
    char *crlf;
    while (!(crlf = bus.in.n ? memmem(bus.in.p, bus.in.n, "\r\n", 2) : NULL))
        if (bus.in.n > 4096 || bus_fill(deadline)) return fail_closed();
    bool ok = bus.in.n >= 3 && !memcmp(bus.in.p, "OK ", 3);
    size_t used = (size_t)(crlf - bus.in.p) + 2;
    memmove(bus.in.p, bus.in.p + used, bus.in.n - used);
    bus.in.n -= used;
    if (!ok) {
        bus_close();
        return fail("g-io-error-quark: Exhausted all available authentication mechanisms (tried: EXTERNAL) (available: EXTERNAL) (0)");
    }
    if (bus_send("BEGIN\r\n", 7, deadline)) return fail_closed();
    buf m = { 0 };
    uint32_t serial = bus_message(&m, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                  "org.freedesktop.DBus", "Hello", "", NULL, 0);
    int st = bus_send(m.p, m.n, deadline);
    buf_free(&m);
    if (st) return fail_closed();
    for (;;) {
        msg r;
        st = bus_recv(deadline, &r);
        if (st == BUS_TIMEOUT) {
            bus_close();
            return fail("g-io-error-quark: Timeout was reached (24)");
        }
        if (st) return fail_closed();
        if (r.reply_serial == serial && (r.type == DB_RETURN || r.type == DB_ERROR))
            return r.type == DB_RETURN ? 0 : fail_closed();
    }
}

/* GLib's registered D-Bus errors: org.freedesktop.DBus.Error.* and, once libnm is loaded,
 * NetworkManager's domains; everything else is G_IO_ERROR_DBUS_ERROR. */
static const char *const gdbus_errors[] = {
    "Failed", "NoMemory", "ServiceUnknown", "NameHasNoOwner", "NoReply", "IOError", "BadAddress",
    "NotSupported", "LimitsExceeded", "AccessDenied", "AuthFailed", "NoServer", "Timeout",
    "NoNetwork", "AddressInUse", "Disconnected", "InvalidArgs", "FileNotFound", "FileExists",
    "UnknownMethod", "TimedOut", "MatchRuleNotFound", "MatchRuleInvalid", "Spawn.ExecFailed",
    "Spawn.ForkFailed", "Spawn.ChildExited", "Spawn.ChildSignaled", "Spawn.Failed",
    "Spawn.FailedToSetup", "Spawn.ConfigInvalid", "Spawn.ServiceNotValid", "Spawn.ServiceNotFound",
    "Spawn.PermissionsInvalid", "Spawn.FileInvalid", "Spawn.NoMemory", "UnixProcessIdUnknown",
    "InvalidSignature", "InvalidFileContent", "SELinuxSecurityContextUnknown",
    "AdtAuditDataUnknown", "ObjectPathInUse", "UnknownObject", "UnknownInterface",
    "UnknownProperty", "PropertyReadOnly",
};
static const char *const nm_agent[] = { "Failed", "PermissionDenied", "InvalidIdentifier",
    "NotRegistered", "NoSecrets", "UserCanceled", NULL };
static const char *const nm_connection[] = { "Failed", "SettingNotFound", "PropertyNotFound",
    "PropertyNotSecret", "MissingSetting", "InvalidSetting", "MissingProperty", "InvalidProperty", NULL };
static const char *const nm_device[] = { "Failed", "CreationFailed", "InvalidConnection",
    "IncompatibleConnection", "NotActive", "NotSoftware", "NotAllowed", "SpecificObjectNotFound",
    "VersionIdMismatch", "MissingDependencies", "InvalidArgument", NULL };
static const char *const nm_manager[] = { "Failed", "PermissionDenied", "UnknownConnection",
    "UnknownDevice", "ConnectionNotAvailable", "ConnectionNotActive", "ConnectionAlreadyActive",
    "DependencyFailed", "AlreadyAsleepOrAwake", "AlreadyEnabledOrDisabled", "UnknownLogLevel",
    "UnknownLogDomain", "InvalidArguments", "MissingPlugin", NULL };
static const char *const nm_secret[] = { "Failed", "PermissionDenied", "InvalidConnection",
    "UserCanceled", "AgentCanceled", "NoSecrets", NULL };
static const char *const nm_settings[] = { "Failed", "PermissionDenied", "NotSupported",
    "InvalidConnection", "ReadOnlyConnection", "UuidExists", "InvalidHostname", "InvalidArguments",
    "VersionIdMismatch", "NotSupportedByPlugin", "FeatureDisabled", "FeatureRemoved", NULL };
static const char *const nm_vpn[] = { "Failed", "StartingInProgress", "AlreadyStarted",
    "StoppingInProgress", "AlreadyStopped", "WrongState", "BadArguments", "LaunchFailed",
    "InvalidConnection", "InteractiveNotSupported", NULL };
static const struct { const char *prefix, *quark; const char *const *nicks; } nm_domains[] = {
    { "org.freedesktop.NetworkManager.AgentManager.", "nm-agent-manager-error-quark", nm_agent },
    { "org.freedesktop.NetworkManager.Settings.Connection.", "nm-connection-error-quark", nm_connection },
    { "org.freedesktop.NetworkManager.Device.", "nm-device-error-quark", nm_device },
    { "org.freedesktop.NetworkManager.", "nm-manager-error-quark", nm_manager },
    { "org.freedesktop.NetworkManager.SecretAgent.", "nm-secret-agent-error-quark", nm_secret },
    { "org.freedesktop.NetworkManager.Settings.", "nm-settings-error-quark", nm_settings },
    { "org.freedesktop.NetworkManager.VPN.Plugin.", "nm-vpn-plugin-error-quark", nm_vpn },
};

static int hexval(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* The GError domain and code GLib gives a remote error name. */
static sv error_domain(const char *name, int mode, int *code)
{
    static const char dbus_prefix[] = "org.freedesktop.DBus.Error.";
    static const char unmapped[] = "org.gtk.GDBus.UnmappedGError.Quark._";
    if (!strncmp(name, dbus_prefix, sizeof dbus_prefix - 1))
        for (size_t i = 0; i < sizeof gdbus_errors / sizeof *gdbus_errors; i++)
            if (!strcmp(name + sizeof dbus_prefix - 1, gdbus_errors[i])) {
                *code = (int)i;
                return LIT("g-dbus-error-quark");
            }
    if (mode != MODE_GIO)
        for (size_t d = 0; d < sizeof nm_domains / sizeof *nm_domains; d++) {
            size_t n = strlen(nm_domains[d].prefix);
            if (strncmp(name, nm_domains[d].prefix, n)) continue;
            for (int i = 0; nm_domains[d].nicks[i]; i++)
                if (!strcmp(name + n, nm_domains[d].nicks[i])) {
                    *code = i;
                    return svz(nm_domains[d].quark);
                }
        }
    if (!strncmp(name, unmapped, sizeof unmapped - 1)) {
        buf q = { 0 };
        const char *s = name + sizeof unmapped - 1;
        bool ok = true;
        for (; *s && *s != '.' && ok; s++) {
            if ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z')) {
                buf_putc(&q, *s);
            } else if (*s == '_' && hexval(s[1]) >= 0 && hexval(s[2]) >= 0) {
                buf_putc(&q, (char)(hexval(s[1]) << 4 | hexval(s[2])));
                s += 2;
            } else {
                ok = false;
            }
        }
        if (ok && !strncmp(s, ".Code", 5)) {
            *code = atoi(s + 5);
            return buf_take(&q);
        }
        buf_free(&q);
    }
    *code = 36;
    return LIT("g-io-error-quark");
}

/* str(GLib.Error) for an error reply; libnm mostly strips the "GDBus.Error:name: " prefix. */
static int dbus_fail(const msg *r, int mode)
{
    const char *name = r->error ? r->error : "";
    buf text = { 0 };
    dv body;
    g_dbus_error = name;
    buf_puts(&text, "GDBus.Error:");
    buf_puts(&text, name);
    buf_puts(&text, ": ");
    if (!strcmp(r->sig, "s") && !msg_body(r, &body)) buf_put(&text, body.v.k[0].v.s, body.v.k[0].n);
    else if (*r->sig) buf_printf(&text, "Error return with body of type “(%s)”: ", r->sig);
    else buf_puts(&text, "Error return with empty body: ");
    sv message = buf_take(&text);
    if (mode == MODE_NM && svpre(message, "GDBus.Error:")) {
        const char *colon = memchr(message.p + 12, ':', message.n - 12);
        if (colon && colon + 1 < message.p + message.n && colon[1] == ' ')
            message = (sv){ colon + 2, message.n - (size_t)(colon + 2 - message.p) };
    }
    int code;
    sv domain = error_domain(name, mode, &code);
    return fail("%.*s: %.*s (%d)", (int)domain.n, domain.p, (int)message.n, message.p, code);
}

/* A blocking method call (g_dbus_connection_call_sync); out receives the reply arguments. */
static int bus_call(const char *dest, const char *path, const char *iface, const char *member,
                    const char *sig, const buf *body, uint8_t flags, int timeout_ms,
                    const char *expect, int mode, dv *out)
{
    g_dbus_error = NULL;
    if (bus_open()) return -1;
    double deadline = monotonic_real() + timeout_ms / 1000.0;
    buf m = { 0 };
    uint32_t serial = bus_message(&m, dest, path, iface, member, sig, body, flags);
    int st = bus_send(m.p, m.n, deadline);
    buf_free(&m);
    for (;;) {
        msg r;
        if (st == BUS_TIMEOUT) return fail("g-io-error-quark: Timeout was reached (24)");
        if (st) return fail_closed();
        st = bus_recv(deadline, &r);
        if (st || r.reply_serial != serial || (r.type != DB_RETURN && r.type != DB_ERROR)) continue;
        if (r.type == DB_ERROR) return dbus_fail(&r, mode);
        if (expect && strcmp(r.sig, expect))
            return fail("g-io-error-quark: Method “%s” returned type “(%s)”, but expected “(%s)” (13)",
                        member, r.sig, expect);
        if (out && msg_body(&r, out)) return fail_closed();
        return 0;
    }
}

static bool key_eq(const dv *a, const dv *b) { return a->n == b->n && !memcmp(a->v.s, b->v.s, a->n); }

/* dict.get(key) on a string-keyed dictionary: the last entry wins. */
static const dv *dict_get(const dv *dict, const char *key)
{
    if (!dict || dict->sig[0] != 'a' || dict->siglen < 2 || dict->sig[1] != '{' ||
        (dict->sig[2] != 's' && dict->sig[2] != 'o'))
        return NULL;
    size_t n = strlen(key);
    for (size_t i = dict->n; i-- > 0;) {
        const dv *k = &dict->v.k[i].v.k[0];
        if (k->n == n && !memcmp(k->v.s, key, n)) return &dict->v.k[i].v.k[1];
    }
    return NULL;
}

/* Iterating a Python dict built from the entries: each key once, first position, last value. */
static const dv *dict_item(const dv *dict, size_t i)
{
    const dv *key = &dict->v.k[i].v.k[0];
    for (size_t j = 0; j < i; j++)
        if (key_eq(&dict->v.k[j].v.k[0], key)) return NULL;
    for (size_t j = dict->n; j-- > i + 1;)
        if (key_eq(&dict->v.k[j].v.k[0], key)) return &dict->v.k[j].v.k[1];
    return &dict->v.k[i].v.k[1];
}

static const dv *prop(const dv *props, const char *name)
{
    const dv *v = dict_get(props, name);
    return v && v->sig[0] == 'v' ? v->v.k : NULL;
}
static const dv *prop_type(const dv *props, const char *name, const char *type)
{
    const dv *v = prop(props, name);
    return v && v->siglen == strlen(type) && !memcmp(v->sig, type, v->siglen) ? v : NULL;
}
static sv prop_text(const dv *props, const char *name)
{
    const dv *v = prop_type(props, name, "s");
    return v ? (sv){ v->v.s, v->n } : LIT("");
}
static const dv *object_iface(const dv *objects, const char *path, const char *iface)
{
    return path ? dict_get(dict_get(objects, path), iface) : NULL;
}

/* bool(value) of the unpacked GVariant. */
static bool truthy(const dv *v)
{
    if (!v) return false;
    switch (v->sig[0]) {
    case 'd': return v->v.d != 0;
    case 's': case 'o': case 'g': case 'a': return v->n > 0;
    case 'v': return truthy(v->v.k);
    case '(': return true;
    default: return v->v.u != 0;
    }
}

/* ------------------------------------------------------------------------- panel snapshots */

/* links: Wi-Fi cards (bit 0 = Wi-Fi 1) connected to the network; adapters: Wi-Fi cards present.
 * Both only reach the launcher when more than one card is plugged in. */
typedef struct { sv id, label, detail; bool connected, remembered, needs_secret; int links; } item;
typedef struct { bool enabled; sv status, error; item *items; size_t n, cap; int adapters; } snapshot;
typedef struct { int kind, op; sv id, name, secret; int link; } request; /* link: Wi-Fi 1..3, 0 = Wi-Fi 1 */
enum { WIFI, BLUETOOTH, CAST, LANES, KIND_COUNT };
enum { OP_REFRESH, OP_SCAN, OP_TOGGLE, OP_CONNECT, OP_DISCONNECT, OP_FORGET };

/* Every outside effect goes through here so the tests can substitute it, like the Python
 * tests patch module functions. */
struct panel_ops {
    int (*snapshot[KIND_COUNT])(snapshot *out);
    int (*action[KIND_COUNT])(const request *rq, snapshot *out);
    int (*cast_snapshot)(bool scan, snapshot *out);
    int (*checked)(const char *const argv[], int timeout, sv *out);
    int (*checked_input)(const char *const argv[], int timeout, sv input, sv *out);
    int (*bluez_objects)(const dv **objects);
    int (*agent_spawn)(const char *const argv[], pid_t *pid);
    bool (*agent_running)(pid_t pid);
    void (*agent_signal)(pid_t pid, int sig);
    bool (*agent_wait)(pid_t pid, double timeout);
    double (*monotonic)(void);
    void (*sleep)(double seconds);
};
static struct panel_ops ops;

static void snap_add(snapshot *s, sv id, sv label, sv detail, bool connected, bool remembered,
                     bool needs_secret)
{
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 16;
        item *p = xalloc(cap * sizeof *p);
        if (s->n) memcpy(p, s->items, s->n * sizeof *p);
        s->items = p;
        s->cap = cap;
    }
    s->items[s->n++] = (item){ id, label, detail, connected, remembered, needs_secret, 0 };
}

/* sorted(..., key=...) over rows carrying a precomputed key; stable through the index. */
typedef struct { item it; int k1, k2, k3; sv text; size_t order; } row;
static int row_cmp(const void *a, const void *b)
{
    const row *x = a, *y = b;
    if (x->k1 != y->k1) return x->k1 < y->k1 ? -1 : 1;
    if (x->k2 != y->k2) return x->k2 < y->k2 ? -1 : 1;
    if (x->k3 != y->k3) return x->k3 < y->k3 ? -1 : 1;
    int c = textcmp(x->text, y->text);
    if (c) return c;
    return (x->order > y->order) - (x->order < y->order);
}
static void rows_sorted_into(snapshot *s, row *rows, size_t n)
{
    if (n) qsort(rows, n, sizeof *rows, row_cmp);
    for (size_t i = 0; i < n; i++) {
        snap_add(s, rows[i].it.id, rows[i].it.label, rows[i].it.detail, rows[i].it.connected,
                 rows[i].it.remembered, rows[i].it.needs_secret);
        s->items[s->n - 1].links = rows[i].it.links;
    }
}

/* str.upper() as far as a Bluetooth address can tell: ASCII letters and U+FB00 ("ff" -> "FF")
 * are the only characters whose upper case consists of hex digits and colons. */
static sv address_upper(sv s)
{
    buf b = { 0 };
    for (size_t i = 0; i < s.n; i++) {
        char c = s.p[i];
        if (c == '\xEF' && i + 2 < s.n && s.p[i + 1] == '\xAC' && s.p[i + 2] == '\x80') {
            buf_puts(&b, "FF");
            i += 2;
        } else {
            buf_putc(&b, c >= 'a' && c <= 'z' ? (char)(c - 32) : c);
        }
    }
    return buf_take(&b);
}

static sv ascii_upper(sv s)
{
    char *t = sdup(s.p, s.n);
    for (size_t i = 0; i < s.n; i++)
        if (t[i] >= 'a' && t[i] <= 'z') t[i] = (char)(t[i] - 32);
    return (sv){ t, s.n };
}

/* Polls test() every 50 ms until it reports done (1) or fails (-1), like pump_until(). */
static int pump_until(int (*test)(void *), void *arg, double timeout, const char *message)
{
    double deadline = ops.monotonic() + timeout;
    mark m = arena_mark();
    while (ops.monotonic() < deadline) {
        arena_release(m);
        int r = test(arg);
        if (r) return r < 0 ? -1 : 0;
        ops.sleep(0.05);
    }
    return fail("%s", message);
}

/* ------------------------------------------------------------------------- NetworkManager */

#define NM_BUS "org.freedesktop.NetworkManager"
#define NM_PATH "/org/freedesktop/NetworkManager"
#define NM_IFACE "org.freedesktop.NetworkManager"
#define NM_DEVICE NM_IFACE ".Device"
#define NM_WIRELESS NM_IFACE ".Device.Wireless"
#define NM_P2P NM_IFACE ".Device.WifiP2P"
#define NM_AP NM_IFACE ".AccessPoint"
#define NM_PEER NM_IFACE ".WifiP2PPeer"
#define NM_ACTIVE NM_IFACE ".Connection.Active"
#define NM_SETTINGS NM_IFACE ".Settings"
#define NM_CONNECTION NM_IFACE ".Settings.Connection"
#define PROPERTIES "org.freedesktop.DBus.Properties"
#define OBJECT_MANAGER "org.freedesktop.DBus.ObjectManager"

/* Wi-Fi cards: the built-in one and up to two USB adapters, each a LaneVertex link. */
#define MAX_LINKS 3
/* iface/mac: connection.interface-name and 802-11-wireless.mac-address ("" when unbound). */
typedef struct { sv ssid; const char *path; sv uuid; const dv *settings; sv iface, mac; } profile;
typedef struct {
    const char *owner;       /* NULL: NetworkManager is not running (libnm: no devices) */
    const dv *objects;       /* a{oa{sa{sv}}} from the ObjectManager, like libnm's cache */
    bool wireless_enabled;
    const char *wifi, *p2p;  /* the built-in NMDeviceWifi (else the first) / first NMDeviceWifiP2P */
    const char *links[MAX_LINKS]; /* Wi-Fi 1..3: wifi, then plugged-in USB adapters */
    int nlinks;
    profile *profiles;
    size_t nprofiles;
} nm_ctx;

static int nm_call(const nm_ctx *c, const char *path, const char *iface, const char *member,
                   const char *sig, const buf *body, int timeout, const char *expect, dv *out)
{
    return bus_call(c->owner, path, iface, member, sig, body, 0, timeout, expect, MODE_NM, out);
}

/* nm_device_wifi_p2p_start_find()/stop_find() report errors without stripping the name. */
static int nm_p2p_call(const nm_ctx *c, const char *member, const buf *body)
{
    return bus_call(c->owner, c->p2p, NM_P2P, member, body ? "a{sv}" : "", body, 0, NM_TIMEOUT, "",
                    MODE_NM_UNSTRIPPED, NULL);
}

/* NM.Client.new(None): name owner, then GetManagedObjects. */
static int nm_load(nm_ctx *c)
{
    memset(c, 0, sizeof *c);
    buf b = { 0 };
    dv reply;
    w_strz(&b, NM_BUS);
    int rc = bus_call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                      "GetNameOwner", "s", &b, 0, NM_TIMEOUT, "s", MODE_NM, &reply);
    buf_free(&b);
    if (rc)
        return g_dbus_error && !strcmp(g_dbus_error, "org.freedesktop.DBus.Error.NameHasNoOwner") ? 0 : -1;
    c->owner = reply.v.k[0].v.s;
    if (nm_call(c, "/org/freedesktop", OBJECT_MANAGER, "GetManagedObjects", "", NULL, NM_TIMEOUT,
                "a{oa{sa{sv}}}", &reply))
        return -1;
    c->objects = &reply.v.k[0];
    const dv *manager = object_iface(c->objects, NM_PATH, NM_IFACE);
    const dv *devices = prop_type(manager, "Devices", "ao");
    c->wireless_enabled = truthy(prop_type(manager, "WirelessEnabled", "b"));
    const char *usb[MAX_LINKS];
    int nusb = 0;
    for (size_t i = 0; devices && i < devices->n; i++) {
        const char *path = devices->v.k[i].v.s;
        const dv *ifaces = dict_get(c->objects, path);
        if (dict_get(ifaces, NM_WIRELESS)) {
            /* Plugged-in USB adapters never take over Wi-Fi 1; they are Wi-Fi 2 and 3. */
            sv udi = prop_text(dict_get(ifaces, NM_DEVICE), "Udi");
            if (udi.n >= 4 && memmem(udi.p, udi.n, "/usb", 4)) {
                if (nusb < MAX_LINKS) usb[nusb++] = path;
            } else if (!c->wifi) {
                c->wifi = path;
            }
        }
        if (!c->p2p && dict_get(ifaces, NM_P2P)) c->p2p = path;
    }
    int next = 0;
    if (!c->wifi && nusb) c->wifi = usb[next++]; /* only adapters: the first one is Wi-Fi 1 */
    if (c->wifi) c->links[c->nlinks++] = c->wifi;
    while (next < nusb && c->nlinks < MAX_LINKS) c->links[c->nlinks++] = usb[next++];
    return 0;
}

static sv ssid_of(const dv *props, const char *key)
{
    const dv *v = prop_type(props, key, "ay");
    return v ? u8_replace(v->v.b, v->n) : LIT("");
}

/* client.get_connections() with an 802-11-wireless setting; invisible ones have no settings. */
static void nm_profiles(nm_ctx *c)
{
    const dv *list = prop_type(object_iface(c->objects, NM_PATH "/Settings", NM_SETTINGS),
                               "Connections", "ao");
    if (!list || !list->n) return;
    c->profiles = xalloc(list->n * sizeof *c->profiles);
    for (size_t i = 0; i < list->n; i++) {
        const char *path = list->v.k[i].v.s;
        dv reply;
        if (!object_iface(c->objects, path, NM_CONNECTION) ||
            nm_call(c, path, NM_CONNECTION, "GetSettings", "", NULL, NM_TIMEOUT, "a{sa{sv}}", &reply))
            continue;
        const dv *settings = &reply.v.k[0], *wireless = dict_get(settings, "802-11-wireless");
        if (!wireless) continue;
        const dv *connection = dict_get(settings, "connection");
        const dv *mac = prop_type(wireless, "mac-address", "ay");
        buf m = { 0 };
        for (size_t j = 0; mac && j < mac->n; j++)
            buf_printf(&m, j ? ":%02X" : "%02X", (unsigned char)mac->v.b[j]);
        c->profiles[c->nprofiles++] = (profile){
            ssid_of(wireless, "ssid"), path, prop_text(connection, "uuid"), settings,
            prop_text(connection, "interface-name"), buf_take(&m) };
    }
}

static sv dev_iface(const nm_ctx *c, const char *dev)
{
    return prop_text(object_iface(c->objects, dev, NM_DEVICE), "Interface");
}
static sv dev_mac(const nm_ctx *c, const char *dev)
{
    return prop_text(object_iface(c->objects, dev, NM_WIRELESS), "PermHwAddress");
}
static bool sv_caseeq(sv a, sv b)
{
    return a.n == b.n && (!a.n || !strncasecmp(a.p, b.p, a.n));
}
/* A profile bound by interface name or MAC to the other card never activates on this one. */
static bool profile_fits(const nm_ctx *c, const profile *p, const char *dev)
{
    if (p->iface.n && !sveq(p->iface, dev_iface(c, dev))) return false;
    return !p->mac.n || sv_caseeq(p->mac, dev_mac(c, dev));
}

/* profiles.get(name): the dictionary comprehension keeps the last profile per SSID; only
 * profiles that may activate on dev count. */
static const profile *nm_profile(const nm_ctx *c, const char *dev, sv name)
{
    for (size_t i = c->nprofiles; i-- > 0;)
        if (sveq(c->profiles[i].ssid, name) && profile_fits(c, &c->profiles[i], dev)) return &c->profiles[i];
    return NULL;
}

static int wifi_context(nm_ctx *c)
{
    if (nm_load(c)) return -1;
    if (!c->wifi) return fail("Wi-Fi adapter unavailable");
    nm_profiles(c);
    return 0;
}

static sv active_ssid(const nm_ctx *c, const char *dev)
{
    const dv *current = prop_type(object_iface(c->objects, dev, NM_WIRELESS), "ActiveAccessPoint", "o");
    const dv *ap = current ? object_iface(c->objects, current->v.s, NM_AP) : NULL;
    return ap ? ssid_of(ap, "Ssid") : LIT("");
}

static bool dev_activated(const nm_ctx *c, const char *dev)
{
    const dv *state = prop_type(object_iface(c->objects, dev, NM_DEVICE), "State", "u");
    return state && state->v.u == 100; /* NM_DEVICE_STATE_ACTIVATED */
}

static bool any_profile(const nm_ctx *c, sv name)
{
    for (size_t j = 0; j < c->nprofiles; j++)
        if (sveq(c->profiles[j].ssid, name)) return true;
    return false;
}

/* The networks the plugged-in cards see, one row per SSID (strongest sighting), connected
 * first; links marks the cards connected to it. With one card the rows read as before. With
 * more, any card's profile makes a network saved: another card joins it through a copy made
 * inside NetworkManager, without asking for the password again. */
static void networks_into(const nm_ctx *c, snapshot *s)
{
    bool multi = c->nlinks > 1;
    sv active[MAX_LINKS];
    size_t count = 0, n = 0;
    for (int k = 0; k < c->nlinks; k++) {
        const dv *aps = prop_type(object_iface(c->objects, c->links[k], NM_WIRELESS), "AccessPoints", "ao");
        count += aps ? aps->n : 0;
        active[k] = active_ssid(c, c->links[k]);
    }
    row *rows = xalloc((count + 1) * sizeof *rows);
    for (int k = 0; k < c->nlinks; k++) {
        const dv *aps = prop_type(object_iface(c->objects, c->links[k], NM_WIRELESS), "AccessPoints", "ao");
        for (size_t i = 0; aps && i < aps->n; i++) {
            const dv *props = object_iface(c->objects, aps->v.k[i].v.s, NM_AP);
            if (!props) continue;
            sv name = ssid_of(props, "Ssid");
            if (!name.n) continue;
            const dv *flags = prop_type(props, "Flags", "u"), *strength = prop_type(props, "Strength", "y");
            bool secured = flags && (flags->v.u & 1);
            int level = strength ? (int)strength->v.u : 0;
            size_t j = 0;
            while (j < n && !sveq(rows[j].it.id, name)) j++;
            if (j == n) {
                rows[n++] = (row){ .it = { .id = name }, .k2 = -level, .k3 = secured, .order = j };
            } else if (level > -rows[j].k2) {
                rows[j].k2 = -level;
                rows[j].k3 = secured;
            }
        }
    }
    for (size_t i = 0; i < n; i++) {
        row *r = &rows[i];
        sv name = r->it.id;
        int links = 0;
        for (int k = 0; k < c->nlinks; k++)
            if (sveq(name, active[k])) links |= 1 << k;
        bool secure = r->k3, connected = links != 0;
        bool saved = nm_profile(c, c->wifi, name) != NULL || (multi && any_profile(c, name));
        buf d = { 0 };
        buf_printf(&d, "%d%%  /  ", -r->k2);
        if (connected && multi) {
            buf_puts(&d, "WI-FI");
            for (int k = 0, first = 1; k < c->nlinks; k++)
                if (links & (1 << k)) {
                    buf_printf(&d, first ? " %d" : " + %d", k + 1);
                    first = 0;
                }
        } else {
            buf_puts(&d, connected ? "CONNECTED" : saved ? "SAVED" : secure ? "SECURE" : "OPEN");
        }
        r->it = (item){ name, name, buf_take(&d), connected, saved, secure && !saved, links };
        r->k1 = !connected;
        r->k3 = 0;
        r->text = casefold(name);
    }
    rows_sorted_into(s, rows, n);
}

/* "Wi-Fi 1: <SSID>   Wi-Fi 2: OFF ..." for every plugged-in card. */
static sv links_status(const nm_ctx *c)
{
    buf b = { 0 };
    for (int k = 0; k < c->nlinks; k++) {
        sv name = active_ssid(c, c->links[k]);
        if (k && !dev_activated(c, c->links[k])) name = LIT("");
        buf_printf(&b, "%sWi-Fi %d: %.*s", k ? "   " : "", k + 1, name.n ? (int)name.n : 3, name.n ? name.p : "OFF");
    }
    return buf_take(&b);
}

static int wifi_snapshot_of(const nm_ctx *c, snapshot *out)
{
    snapshot s = { .enabled = c->wireless_enabled, .adapters = c->nlinks };
    networks_into(c, &s);
    snap_add(&s, LIT("@other"), LIT("Other network"), LIT("SSID / password"), false, false, true);
    sv active = active_ssid(c, c->wifi);
    s.status = c->nlinks > 1 ? links_status(c) : active.n ? active : c->wireless_enabled ? LIT("ON") : LIT("OFF");
    *out = s;
    return 0;
}

static int wifi_snapshot_real(snapshot *out)
{
    nm_ctx c;
    if (wifi_context(&c)) return -1;
    return wifi_snapshot_of(&c, out);
}

/* Properties.Get for the polls that stand in for libnm's signal-updated cache. */
static int nm_get(const nm_ctx *c, const char *path, const char *iface, const char *name,
                  double deadline, const dv **value)
{
    buf b = { 0 };
    dv reply;
    int ms = ms_left(deadline);
    w_strz(&b, iface);
    w_strz(&b, name);
    int rc = nm_call(c, path, PROPERTIES, "Get", "ss", &b, ms ? ms : 1, "v", &reply);
    buf_free(&b);
    if (rc) return -1;
    *value = reply.v.k[0].v.k;
    return 0;
}

struct poll_arg { const nm_ctx *c; const char *path; double deadline; bool target; int64_t previous; };

static int poll_enabled(void *p)
{
    struct poll_arg *a = p;
    const dv *v;
    return !nm_get(a->c, NM_PATH, NM_IFACE, "WirelessEnabled", a->deadline, &v) &&
           v->sig[0] == 'b' && (bool)v->v.u == a->target;
}

static int poll_scan(void *p)
{
    struct poll_arg *a = p;
    const dv *v;
    return !nm_get(a->c, a->path, NM_WIRELESS, "LastScan", a->deadline, &v) && v->sig[0] == 'x' &&
           v->v.i > a->previous;
}

static int poll_active(void *p)
{
    struct poll_arg *a = p;
    const dv *v;
    if (nm_get(a->c, a->path, NM_ACTIVE, "State", a->deadline, &v))
        return g_dbus_error ? fail("Connection failed; check the password") : 0; /* object gone */
    if (v->sig[0] != 'u') return 0;
    if (v->v.u == 3 || v->v.u == 4) return fail("Connection failed; check the password");
    return v->v.u == 2;
}

/* GI stores gchararray values only up to an embedded NUL. */
static sv until_nul(sv s)
{
    const char *z = memchr(s.p, 0, s.n);
    return z ? (sv){ s.p, (size_t)(z - s.p) } : s;
}

static void uuid4(char out[37])
{
    unsigned char r[16];
    size_t got = 0;
    while (got < sizeof r) {
        ssize_t k = getrandom(r + got, sizeof r - got, 0);
        if (k > 0) got += (size_t)k;
        else if (k < 0 && errno != EINTR) break;
    }
    if (got < sizeof r) { /* getrandom unavailable: the kernel pool via the device */
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        while (fd >= 0 && got < sizeof r) {
            ssize_t k = read(fd, r + got, sizeof r - got);
            if (k > 0) got += (size_t)k;
            else if (k == 0 || errno != EINTR) break;
        }
        if (fd >= 0) close(fd);
        if (got < sizeof r) out_of_memory();
    }
    r[6] = (unsigned char)((r[6] & 0x0F) | 0x40);
    r[8] = (unsigned char)((r[8] & 0x3F) | 0x80);
    static const char hex[] = "0123456789abcdef";
    size_t n = 0;
    for (size_t i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
        out[n++] = hex[r[i] >> 4];
        out[n++] = hex[r[i] & 15];
    }
    out[n] = 0;
}

/* commit_changes() sends nm_connection_to_dbus(ALL) of the profile libnm read with GetSettings,
 * psk set. libnm serializes with the client's rules, which differ from the daemon's in a few
 * properties: it leaves out the runtime seen-bssids and the legacy ipv4/ipv6 addresses/routes
 * the daemon adds next to address-data/route-data (NetworkManager ignores those then), always
 * writes autoconnect-ports, permissions and mac-address-denylist, adds 802-11-wireless.security
 * once a security setting exists, and orders properties by name and a new security setting
 * right after 802-11-wireless. Verified byte for byte against libnm 1.56 on the Claw. */
typedef struct { const char *name; const dv *value; } prop_entry;

static int prop_entry_cmp(const void *a, const void *b)
{
    return strcmp(((const prop_entry *)a)->name, ((const prop_entry *)b)->name);
}

static const dv *dv_text(const char *sig, const char *s, size_t n)
{
    dv *v = xalloc(sizeof *v);
    *v = (dv){ .sig = sig, .siglen = (uint8_t)strlen(sig), .n = (uint32_t)n };
    v->v.s = s;
    return v;
}

static const dv *dv_int(int32_t x)
{
    dv *v = xalloc(sizeof *v);
    *v = (dv){ .sig = "i", .siglen = 1 };
    v->v.u = (uint32_t)x;
    return v;
}

static void w_sorted_section(buf *w, const char *name, prop_entry *e, size_t n)
{
    qsort(e, n, sizeof *e, prop_entry_cmp);
    size_t at = w_section(w, name);
    for (size_t i = 0; i < n; i++) {
        w_pad(w, 8);
        w_strz(w, e[i].name);
        w_sig(w, e[i].value->sig, e[i].value->siglen);
        w_value(w, e[i].value);
    }
    w_close(w, at, '{');
}

static void w_profile_with_psk(buf *w, const dv *settings, sv psk)
{
    bool had = dict_get(settings, "802-11-wireless-security") != NULL;
    const dv *secret = dv_text("s", psk.p, psk.n), *none = dv_text("as", NULL, 0);
    size_t at = w_open(w, '{');
    for (size_t i = 0; i < settings->n; i++) {
        const char *name = settings->v.k[i].v.k[0].v.s;
        const dv *props = &settings->v.k[i].v.k[1];
        bool connection = !strcmp(name, "connection"), wireless = !strcmp(name, "802-11-wireless");
        bool security = !strcmp(name, "802-11-wireless-security");
        bool ip = !strcmp(name, "ipv4") || !strcmp(name, "ipv6");
        prop_entry *e = xalloc((props->n + 4) * sizeof *e);
        size_t n = 0;
        for (size_t j = 0; j < props->n; j++) {
            const char *key = props->v.k[j].v.k[0].v.s;
            if ((security && !strcmp(key, "psk")) || (wireless && !strcmp(key, "seen-bssids")) ||
                (ip && !strcmp(key, "addresses") && dict_get(props, "address-data")) ||
                (ip && !strcmp(key, "routes") && dict_get(props, "route-data")))
                continue;
            e[n++] = (prop_entry){ key, props->v.k[j].v.k[1].v.k };
        }
        if (connection && !dict_get(props, "autoconnect-ports")) e[n++] = (prop_entry){ "autoconnect-ports", dv_int(-1) };
        if (connection && !dict_get(props, "permissions")) e[n++] = (prop_entry){ "permissions", none };
        if (wireless && !dict_get(props, "mac-address-denylist")) e[n++] = (prop_entry){ "mac-address-denylist", none };
        if (wireless && !dict_get(props, "security"))
            e[n++] = (prop_entry){ "security", dv_text("s", "802-11-wireless-security", 24) };
        if (security) e[n++] = (prop_entry){ "psk", secret };
        w_sorted_section(w, name, e, n);
        if (wireless && !had) {
            prop_entry add[2] = { { "key-mgmt", dv_text("s", "wpa-psk", 7) }, { "psk", secret } };
            w_sorted_section(w, "802-11-wireless-security", add, 2);
        }
    }
    w_close(w, at, '{');
}

/* nm_connection_to_dbus(ALL) of the new NMSimpleConnection, byte for byte what libnm sends. */
static void w_new_connection(buf *w, sv name, const char *uuid, bool hidden, sv secret)
{
    sv id = until_nul(name), psk = until_nul(secret);
    size_t at = w_open(w, '{');
    size_t s = w_section(w, "connection");
    w_entry_i(w, "autoconnect-ports", -1);
    w_entry_s(w, "id", id.p, id.n);
    w_entry_empty_as(w, "permissions");
    w_entry_s(w, "type", "802-11-wireless", 15);
    w_entry_s(w, "uuid", uuid, strlen(uuid));
    w_close(w, s, '{');
    s = w_section(w, "802-11-wireless");
    if (hidden) w_entry_b(w, "hidden", true);
    w_entry_empty_as(w, "mac-address-denylist");
    w_entry_s(w, "mode", "infrastructure", 14);
    if (secret.n) w_entry_s(w, "security", "802-11-wireless-security", 24);
    w_entry_ay(w, "ssid", name.p, name.n);
    w_close(w, s, '{');
    if (secret.n) {
        s = w_section(w, "802-11-wireless-security");
        w_entry_s(w, "key-mgmt", "wpa-psk", 7);
        w_entry_s(w, "psk", psk.p, psk.n);
        w_close(w, s, '{');
    }
    w_close(w, at, '{');
}

/* "AA:BB:..." to bytes; false unless it is a well-formed MAC address. */
static bool mac_bytes(sv text, char out[6])
{
    if (text.n != 17) return false;
    for (size_t i = 0; i < 6; i++) {
        unsigned v = 0;
        for (size_t j = 0; j < 2; j++) {
            char ch = text.p[i * 3 + j];
            int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                    : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + (unsigned)d;
        }
        if (i < 5 && text.p[i * 3 + 2] != ':') return false;
        out[i] = (char)v;
    }
    return true;
}

/* A new profile for Wi-Fi 2 or 3 (card k > 0): bound to the card's permanent MAC and routed
 * behind Wi-Fi 1 (metric 600 + 100 k), so ordinary traffic and SSH keep the built-in card;
 * LaneVertex binds its lanes to the interfaces itself. The password only travels over D-Bus. */
static void w_new_link_connection(buf *w, sv name, const char *uuid, sv secret, sv mac, int k)
{
    sv psk = until_nul(secret), ssid = until_nul(name);
    char hw[6];
    buf id = { 0 };
    buf_put(&id, ssid.p, ssid.n);
    buf_printf(&id, " Wi-Fi %d", k + 1);
    sv label = buf_take(&id);
    size_t at = w_open(w, '{');
    size_t s = w_section(w, "connection");
    w_entry_s(w, "id", label.p, label.n);
    w_entry_s(w, "type", "802-11-wireless", 15);
    w_entry_s(w, "uuid", uuid, strlen(uuid));
    w_close(w, s, '{');
    s = w_section(w, "802-11-wireless");
    if (mac_bytes(mac, hw)) w_entry_ay(w, "mac-address", hw, 6);
    w_entry_s(w, "mode", "infrastructure", 14);
    if (secret.n) w_entry_s(w, "security", "802-11-wireless-security", 24);
    w_entry_ay(w, "ssid", name.p, name.n);
    w_close(w, s, '{');
    if (secret.n) {
        s = w_section(w, "802-11-wireless-security");
        w_entry_s(w, "key-mgmt", "wpa-psk", 7);
        w_entry_s(w, "psk", psk.p, psk.n);
        w_close(w, s, '{');
    }
    for (int family = 4; family <= 6; family += 2) {
        s = w_section(w, family == 4 ? "ipv4" : "ipv6");
        w_entry_s(w, "method", "auto", 4);
        w_entry_x(w, "route-metric", 600 + 100 * k);
        w_close(w, s, '{');
    }
    w_close(w, at, '{');
}

static int link_index(const nm_ctx *c, const char *dev)
{
    for (int k = 0; k < c->nlinks; k++)
        if (c->links[k] == dev) return k;
    return 0;
}

static int wifi_connect(const nm_ctx *c, const char *dev, sv identity, sv name, sv secret)
{
    if (!name.n || name.n > 32) return fail("Network name must contain 1–32 bytes");
    const profile *pf = nm_profile(c, dev, name);
    buf b = { 0 };
    dv reply;
    int rc;
    if (pf) {
        if (secret.n) {
            w_profile_with_psk(&b, pf->settings, until_nul(secret));
            w_u32(&b, 1); /* NM_SETTINGS_UPDATE2_FLAG_TO_DISK */
            w_close(&b, w_open(&b, '{'), '{');
            rc = nm_call(c, pf->path, NM_CONNECTION, "Update2", "a{sa{sv}}ua{sv}", &b, NM_TIMEOUT,
                         "a{sv}", NULL);
            buf_free(&b);
            if (rc) return -1;
        }
        w_strz(&b, pf->path);
        w_strz(&b, dev);
        w_strz(&b, "/");
        rc = nm_call(c, NM_PATH, NM_IFACE, "ActivateConnection", "ooo", &b, NM_TIMEOUT, "o", &reply);
    } else {
        char uuid[37];
        uuid4(uuid);
        if (dev == c->wifi) w_new_connection(&b, name, uuid, sveqz(identity, "@other"), secret);
        else w_new_link_connection(&b, name, uuid, secret, dev_mac(c, dev), link_index(c, dev));
        w_strz(&b, dev);
        w_strz(&b, "/");
        rc = nm_call(c, NM_PATH, NM_IFACE, "AddAndActivateConnection", "a{sa{sv}}oo", &b,
                     NM_TIMEOUT, "oo", &reply);
    }
    buf_free(&b);
    if (rc) return -1;
    struct poll_arg a = { c, reply.v.k[pf ? 0 : 1].v.s, 0, false, 0 };
    a.deadline = monotonic_real() + 35;
    return pump_until(poll_active, &a, 35, "Connection timed out; check the password");
}

/* Card k joins a network: through a profile bound to it (Wi-Fi 1 also through an unbound one,
 * as before), else through a copy of another card's profile made inside NetworkManager (the
 * password is never read; an unbound original is pinned to Wi-Fi 1 so it never moves over),
 * else through a new profile. */
static int link_connect(const nm_ctx *c, int k, sv identity, sv name, sv secret)
{
    const char *dev = c->links[k];
    const profile *own = nm_profile(c, dev, name), *source = NULL;
    if (own && (k == 0 || own->iface.n || own->mac.n)) return wifi_connect(c, dev, identity, name, secret);
    for (size_t i = c->nprofiles; i-- > 0 && !source;)
        if (sveq(c->profiles[i].ssid, name)) source = &c->profiles[i];
    if (!source || secret.n || sveqz(identity, "@other")) return wifi_connect(c, dev, identity, name, secret);
    sv mac = dev_mac(c, dev), one = dev_iface(c, c->wifi), iface = dev_iface(c, dev);
    buf l = { 0 };
    buf_put(&l, name.p, name.n);
    buf_printf(&l, " Wi-Fi %d", k + 1);
    buf_putc(&l, 0);
    const char *uuid = sdup(source->uuid.p, source->uuid.n), *label = buf_take(&l).p;
    const char *clone[] = { "nmcli", "connection", "clone", "uuid", uuid, label, NULL };
    sv said;
    if (ops.checked(clone, 35, &said)) return -1;
    /* "<old> (<uuid>) cloned as <new> (<uuid>)." */
    const char *open = NULL, *close = NULL;
    for (size_t i = 0; i < said.n; i++) {
        if (said.p[i] == '(') open = said.p + i + 1;
        if (said.p[i] == ')') close = said.p + i;
    }
    if (!open || !close || close <= open) return fail("Could not copy the saved network");
    const char *copy = sdup(open, (size_t)(close - open));
    char metric[16];
    snprintf(metric, sizeof metric, "%d", k ? 600 + 100 * k : -1);
    const char *bind[] = { "nmcli", "connection", "modify", "uuid", copy, "connection.interface-name", "",
                           "802-11-wireless.mac-address", sdup(mac.p, mac.n), "ipv4.route-metric", metric,
                           "ipv6.route-metric", metric, "connection.autoconnect", "yes", NULL };
    if (ops.checked(bind, 35, NULL)) return -1;
    if (k && !source->iface.n && !source->mac.n) {
        const char *keep[] = { "nmcli", "connection", "modify", "uuid", uuid, "connection.interface-name",
                               sdup(one.p, one.n), NULL };
        if (ops.checked(keep, 35, NULL)) return -1;
    }
    const char *up[] = { "nmcli", "--wait", "35", "connection", "up", "uuid", copy, "ifname",
                         sdup(iface.p, iface.n), NULL };
    return ops.checked(up, 45, NULL);
}

static int wifi_action_real(const request *rq, snapshot *out)
{
    nm_ctx c;
    if (wifi_context(&c)) return -1;
    if (rq->link > c.nlinks) return fail("Wi-Fi %d is not plugged in", rq->link);
    int k = rq->link ? rq->link - 1 : 0;
    sv name = sveqz(rq->id, "@other") ? rq->name : rq->id;
    sv iface = dev_iface(&c, c.links[k]);
    const char *dev = sdup(iface.p, iface.n);
    switch (rq->op) {
    case OP_TOGGLE: {
        buf b = { 0 };
        struct poll_arg a = { &c, NM_PATH, monotonic_real() + 3, !c.wireless_enabled, 0 };
        w_strz(&b, NM_IFACE);
        w_strz(&b, "WirelessEnabled");
        w_sig(&b, "b", 1);
        w_u32(&b, a.target);
        /* nm_client_wireless_set_enabled(): synchronous, no flags, 2 s, errors ignored */
        (void)bus_call(c.owner, NM_PATH, PROPERTIES, "Set", "ssv", &b, 0, 2000, NULL, MODE_NM, NULL);
        buf_free(&b);
        a.deadline = monotonic_real() + 3;
        if (pump_until(poll_enabled, &a, 3, "Wi-Fi toggle failed")) return -1;
        break;
    }
    case OP_SCAN: { /* every plugged-in card; Wi-Fi 1's scan time marks the end */
        const dv *last = prop_type(object_iface(c.objects, c.wifi, NM_WIRELESS), "LastScan", "x");
        struct poll_arg a = { &c, c.wifi, 0, false, last ? last->v.i : -1 };
        for (int j = 0; j < c.nlinks; j++) {
            sv each = dev_iface(&c, c.links[j]);
            const char *argv[] = { "nmcli", "device", "wifi", "rescan", "ifname", sdup(each.p, each.n), NULL };
            if (ops.checked(argv, 35, NULL)) return -1;
        }
        a.deadline = monotonic_real() + 15;
        if (pump_until(poll_scan, &a, 15, "Wi-Fi scan timed out")) return -1;
        break;
    }
    case OP_DISCONNECT: {
        const char *argv[] = { "nmcli", "device", "disconnect", dev, NULL };
        if (ops.checked(argv, 35, NULL)) return -1;
        break;
    }
    case OP_FORGET: { /* with several cards: every card's profile of that network */
        const profile *pf = nm_profile(&c, c.wifi, name);
        if (c.nlinks < 2) {
            if (!pf) return fail("Saved network unavailable");
            const char *argv[] = { "nmcli", "connection", "delete", "uuid", sdup(pf->uuid.p, pf->uuid.n), NULL };
            if (ops.checked(argv, 35, NULL)) return -1;
            break;
        }
        bool any = false;
        for (size_t i = 0; i < c.nprofiles; i++) {
            if (!sveq(c.profiles[i].ssid, name)) continue;
            const char *argv[] = { "nmcli", "connection", "delete", "uuid",
                                   sdup(c.profiles[i].uuid.p, c.profiles[i].uuid.n), NULL };
            if (ops.checked(argv, 35, NULL)) return -1;
            any = true;
        }
        if (!any) return fail("Saved network unavailable");
        break;
    }
    case OP_CONNECT:
        if (link_connect(&c, k, rq->id, name, rq->secret)) return -1;
        break;
    default:
        break;
    }
    return wifi_snapshot_real(out);
}

/* ------------------------------------------------------------------------------ LaneVertex */

/* LaneVertex splits one download over every connected Wi-Fi card. The page shows each
 * plugged-in card (Connect/Disconnect) and runs a real multi-link download. */
#define LANEVERTEX_BIN "/usr/local/bin/lanevertex"
/* Permanent URL, strong ETag + ranges, 352,269,932 bytes: large enough that LaneVertex splits
 * by measured link speed (a 117 MB file came out an even split, i.e. slow-link bound). */
#define LANE_TEST_URL "https://download.blender.org/release/Blender4.2/blender-4.2.0-linux-x64.tar.xz"
#define LANE_TEST_LIMIT "400000000"

static const char *lane_result_path(const char *suffix)
{
    const char *home = getenv("HOME");
    if (!home || !*home) return NULL;
    buf b = { 0 };
    buf_printf(&b, "%s/.local/state/claw/lanevertex-test%s", home, suffix);
    buf_putc(&b, 0);
    return buf_take(&b).p;
}

static sv lane_last_result(void)
{
    const char *path = lane_result_path("");
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) return LIT("");
    char text[160];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    while (n && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
    return (sv){ sdup(text, n), n };
}

static void lane_save_result(sv text)
{
    const char *path = lane_result_path(""), *temp = lane_result_path(".new");
    FILE *f = temp ? fopen(temp, "we") : NULL;
    if (!f) return;
    bool ok = fwrite(text.p, 1, text.n, f) == text.n && fputc('\n', f) != EOF;
    if (fclose(f) || !ok || rename(temp, path)) unlink(temp);
}

static int active_strength(const nm_ctx *c, const char *dev)
{
    const dv *current = prop_type(object_iface(c->objects, dev, NM_WIRELESS), "ActiveAccessPoint", "o");
    const dv *ap = current ? object_iface(c->objects, current->v.s, NM_AP) : NULL;
    const dv *strength = prop_type(ap, "Strength", "y");
    return strength ? (int)strength->v.u : 0;
}

static int lanes_snapshot_of(const nm_ctx *c, snapshot *out)
{
    snapshot s = { .enabled = c->wireless_enabled };
    int ready = 0;
    for (int k = 0; k < c->nlinks; k++) ready += dev_activated(c, c->links[k]);
    sv last = lane_last_result();
    buf shown = { 0 }; /* a stored result, never a live value */
    if (last.n) buf_printf(&shown, "LAST  %.*s", (int)last.n, last.p);
    snap_add(&s, LIT("@test"), LIT("Speed test  (352 MB)"),
             last.n ? buf_take(&shown) : ready > 1 ? LIT("ALL CONNECTED WI-FI") : LIT("CONNECT TWO WI-FI"), false, false, false);
    for (int k = 0; k < c->nlinks; k++) { /* only cards that are plugged in */
        bool on = dev_activated(c, c->links[k]);
        sv ssid = active_ssid(c, c->links[k]);
        buf id = { 0 }, label = { 0 }, d = { 0 };
        buf_printf(&id, "@link%d", k + 1);
        buf_printf(&label, "Wi-Fi %d", k + 1);
        if (on && ssid.n) buf_printf(&d, "%.*s  /  %d%%", (int)ssid.n, ssid.p, active_strength(c, c->links[k]));
        else buf_puts(&d, "OFF");
        snap_add(&s, buf_take(&id), buf_take(&label), buf_take(&d), on, false, false);
    }
    s.status = links_status(c);
    *out = s;
    return 0;
}

static int lanes_snapshot_real(snapshot *out)
{
    nm_ctx c;
    if (wifi_context(&c)) return -1;
    return lanes_snapshot_of(&c, out);
}

static uint64_t jbytes(const jv *v)
{
    if (!v || v->t != J_STR || !v->n || v->n > 20) return 0;
    uint64_t x = 0;
    for (size_t i = 0; i < v->n; i++) {
        if (v->s[i] < '0' || v->s[i] > '9') return 0;
        x = x * 10 + (uint64_t)(v->s[i] - '0');
    }
    return x;
}

/* One real download split by LaneVertex over every connected card; the result stays on the
 * row. Fastest link first: LaneVertex streams its first lane's opening range, so a slow first
 * lane became the tail on the Claw (16.9 MB/s; fast lane first 28.2 MB/s). */
static int lane_test(const nm_ctx *c)
{
    int lane[MAX_LINKS], n = 0;
    for (int k = 0; k < c->nlinks; k++)
        if (dev_activated(c, c->links[k])) lane[n++] = k;
    if (n < 2) return fail("Connect at least two Wi-Fi first");
    unsigned rate[MAX_LINKS];
    for (int i = 0; i < n; i++) {
        const dv *r = prop_type(object_iface(c->objects, c->links[lane[i]], NM_WIRELESS), "Bitrate", "u");
        rate[i] = r ? r->v.u : 0;
    }
    for (int i = 1; i < n; i++) /* stable insertion sort, fastest first */
        for (int j = i; j > 0 && rate[j] > rate[j - 1]; j--) {
            int t = lane[j]; lane[j] = lane[j - 1]; lane[j - 1] = t;
            unsigned u = rate[j]; rate[j] = rate[j - 1]; rate[j - 1] = u;
        }
    char target[64];
    snprintf(target, sizeof target, "/tmp/claw-lanevertex-test-%d.bin", (int)getpid());
    unlink(target);
    static const char *const tail[] = { "--max-object-bytes", LANE_TEST_LIMIT, "--body-budget-bytes", "1200000000",
                                        "--timeout", "120000", "--format", "json" };
    /* 6 leading words, a --path pair per lane, the tail and the terminating NULL */
    const char *argv[6 + 2 * MAX_LINKS + sizeof tail / sizeof *tail + 1] = {
        LANEVERTEX_BIN, "download", "run-auto", "--url-stdin", "--destination", target };
    int at = 6;
    for (int i = 0; i < n; i++) {
        sv name = dev_iface(c, c->links[lane[i]]);
        buf b = { 0 };
        buf_printf(&b, "%.*s:local:" LANE_TEST_LIMIT, (int)name.n, name.p);
        buf_putc(&b, 0);
        argv[at++] = "--path";
        argv[at++] = buf_take(&b).p;
    }
    for (size_t i = 0; i < sizeof tail / sizeof *tail; i++) argv[at++] = tail[i];
    argv[at] = NULL;
    double start = ops.monotonic();
    sv json;
    int rc = ops.checked_input(argv, 130, LIT(LANE_TEST_URL "\n"), &json);
    double seconds = ops.monotonic() - start;
    unlink(target);
    if (rc) return -1;
    jv root;
    if (json_parse(py_strip(json), false, &root) || root.t != J_OBJ) return fail("LaneVertex gave no result");
    const jv *lanes = jget(&root, "lanes");
    uint64_t total = jbytes(jget(&root, "committed_bytes")), part[MAX_LINKS] = { 0 }, sum = 0;
    for (int i = 0; lanes && lanes->t == J_ARR && i < (int)lanes->n && i < n; i++)
        sum += part[i] = jbytes(jget(&lanes->k[i], "body_bytes"));
    if (!total || seconds <= 0 || !sum) return fail("LaneVertex test incomplete");
    buf b = { 0 };
    buf_printf(&b, "%.1f MB/s  /", (double)total / seconds / 1e6);
    int left = 100;
    for (int i = 0; i < n; i++) {
        int share = i + 1 < n ? (int)(100.0 * (double)part[i] / (double)sum + 0.5) : left;
        left -= share;
        buf_printf(&b, "  WI-FI %d %d%%", lane[i] + 1, share);
    }
    lane_save_result(buf_take(&b));
    return 0;
}

static int lanes_action_real(const request *rq, snapshot *out)
{
    nm_ctx c;
    if (wifi_context(&c)) return -1;
    if (rq->op == OP_TOGGLE || rq->op == OP_SCAN) { /* the same switches as the Wi-Fi page */
        snapshot ignored;
        request all = *rq;
        all.link = 0;
        if (wifi_action_real(&all, &ignored)) return -1;
        return lanes_snapshot_real(out);
    }
    if (rq->op == OP_CONNECT && sveqz(rq->id, "@test")) {
        if (lane_test(&c)) return -1;
        return lanes_snapshot_real(out);
    }
    int k = rq->id.n == 6 && svpre(rq->id, "@link") ? rq->id.p[5] - '1' : -1;
    if (k < 0 || k >= c.nlinks) return fail("That Wi-Fi is not plugged in");
    sv iface = dev_iface(&c, c.links[k]);
    if (rq->op == OP_CONNECT || rq->op == OP_DISCONNECT) {
        const char *argv[] = { "nmcli", "device", rq->op == OP_CONNECT ? "connect" : "disconnect",
                               sdup(iface.p, iface.n), NULL };
        if (ops.checked(argv, 45, NULL)) return -1;
    }
    return lanes_snapshot_real(out);
}

/* ------------------------------------------------------------------------------- Bluetooth */

static int bluez_objects_real(const dv **objects)
{
    dv reply;
    if (bus_call("org.bluez", "/", OBJECT_MANAGER, "GetManagedObjects", "", NULL, 0, 3000,
                 "a{oa{sa{sv}}}", MODE_GIO, &reply))
        return -1;
    *objects = &reply.v.k[0];
    return 0;
}

static int bluetooth_snapshot_of(const dv *objects, snapshot *out)
{
    bool enabled = false, adapters = false;
    size_t n = 0;
    row *rows = xalloc((objects->n + 1) * sizeof *rows);
    for (size_t i = 0; i < objects->n; i++) {
        const dv *ifaces = dict_item(objects, i);
        if (!ifaces) continue;
        const dv *adapter = dict_get(ifaces, "org.bluez.Adapter1");
        if (adapter) {
            adapters = true;
            enabled = enabled || truthy(prop(adapter, "Powered"));
        }
        const dv *device = dict_get(ifaces, "org.bluez.Device1");
        sv address = prop_text(device, "Address");
        if (!device || !device->n || !address.n) continue;
        bool connected = truthy(prop(device, "Connected")), paired = truthy(prop(device, "Paired"));
        if (!paired && !connected && !dict_get(device, "RSSI")) continue;
        address = ascii_upper(address);
        sv label = prop_text(device, "Alias");
        if (!label.n) label = prop_text(device, "Name");
        if (!label.n) label = address;
        rows[n] = (row){ .it = { address, label, connected ? LIT("CONNECTED") : paired ? LIT("SAVED") : LIT("AVAILABLE"),
                                 connected, paired, false, 0 },
                         .k1 = !connected, .k2 = !paired, .text = casefold(label), .order = n };
        n++;
    }
    snapshot s = { .enabled = enabled,
                   .status = enabled ? LIT("ON") : adapters ? LIT("OFF") : LIT("Adapter unavailable") };
    rows_sorted_into(&s, rows, n);
    *out = s;
    return 0;
}

static int bluetooth_snapshot_real(snapshot *out)
{
    const dv *objects;
    if (ops.bluez_objects(&objects)) return -1;
    return bluetooth_snapshot_of(objects, out);
}

/* The first Device1 (in dict order) whose upper-cased address matches. */
static const char *bluez_device(const dv *objects, sv address, const dv **device)
{
    for (size_t i = 0; i < objects->n; i++) {
        const dv *ifaces = dict_item(objects, i), *d = dict_get(ifaces, "org.bluez.Device1");
        if (d && sveq(ascii_upper(prop_text(d, "Address")), address)) {
            if (device) *device = d;
            return objects->v.k[i].v.k[0].v.s;
        }
    }
    return NULL;
}

static bool valid_address(sv a)
{
    if (a.n != 17) return false;
    for (size_t i = 0; i < 17; i++) {
        char c = a.p[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

static int bluetooth_pair(const char *address, int timeout)
{
    char seconds[16];
    snprintf(seconds, sizeof seconds, "%d", timeout);
    const char *argv[] = { "bluetoothctl", "--agent", "NoInputNoOutput", "--timeout", seconds,
                           "pair", address, NULL };
    pid_t pid;
    if (ops.agent_spawn(argv, &pid)) return -1;
    double deadline = ops.monotonic() + timeout, paired_at = 0;
    int rc;
    mark m = arena_mark();
    for (;;) {
        if (!(ops.monotonic() < deadline)) {
            rc = fail("Pairing timed out");
            break;
        }
        arena_release(m);
        const dv *objects, *state = NULL;
        if (ops.bluez_objects(&objects)) {
            rc = -1;
            break;
        }
        bluez_device(objects, svz(address), &state);
        bool paired = truthy(prop(state, "Paired"));
        if (paired) {
            if (!paired_at) paired_at = ops.monotonic();
            if (truthy(prop(state, "Connected")) || ops.monotonic() - paired_at > 2) {
                rc = 0;
                break;
            }
        }
        if (!ops.agent_running(pid)) {
            rc = paired ? 0 : fail("Pairing failed");
            break;
        }
        ops.sleep(0.25);
    }
    if (ops.agent_running(pid)) { /* finally: reap the agent this call owns */
        ops.agent_signal(pid, SIGTERM);
        if (!ops.agent_wait(pid, 2)) {
            ops.agent_signal(pid, SIGKILL);
            if (!ops.agent_wait(pid, 2)) rc = fail_timeout(argv, 2);
        }
    }
    return rc;
}

static int bluez_set(const char *path, const char *iface, const char *name, bool value)
{
    buf b = { 0 };
    w_strz(&b, iface);
    w_strz(&b, name);
    w_sig(&b, "b", 1);
    w_u32(&b, value);
    int rc = bus_call("org.bluez", path, PROPERTIES, "Set", "ssv", &b, 0, 3000, NULL, MODE_GIO, NULL);
    buf_free(&b);
    return rc;
}

static int bluetooth_action_real(const request *rq, snapshot *out)
{
    const dv *objects;
    if (ops.bluez_objects(&objects)) return -1;
    sv address = address_upper(rq->id);
    if (rq->op == OP_TOGGLE) {
        const char *adapter = NULL;
        const dv *props = NULL;
        for (size_t i = 0; i < objects->n && !adapter; i++) {
            const dv *ifaces = dict_item(objects, i);
            if ((props = dict_get(ifaces, "org.bluez.Adapter1"))) adapter = objects->v.k[i].v.k[0].v.s;
        }
        if (!adapter) return fail("Bluetooth adapter unavailable");
        if (bluez_set(adapter, "org.bluez.Adapter1", "Powered", !truthy(prop(props, "Powered")))) return -1;
    } else if (rq->op == OP_SCAN) {
        const char *argv[] = { "bluetoothctl", "--timeout", "8", "scan", "on", NULL };
        if (ops.checked(argv, 12, NULL)) return -1;
    } else if (rq->op == OP_CONNECT || rq->op == OP_DISCONNECT || rq->op == OP_FORGET) {
        if (!valid_address(address)) return fail("Invalid device address");
        const dv *device = NULL;
        const char *path = bluez_device(objects, address, &device);
        if (!path) return fail("Device unavailable; scan again");
        if (rq->op == OP_FORGET) {
            const char *argv[] = { "bluetoothctl", "remove", address.p, NULL };
            if (ops.checked(argv, 12, NULL)) return -1;
        } else if (rq->op == OP_DISCONNECT) {
            if (bus_call("org.bluez", path, "org.bluez.Device1", "Disconnect", "", NULL, 0, 20000,
                         NULL, MODE_GIO, NULL))
                return -1;
        } else {
            /* The installed NoInputNoOutput agent supports handheld pads and headphones. */
            if (!truthy(prop(device, "Paired")) && bluetooth_pair(address.p, 30)) return -1;
            if (bluez_set(path, "org.bluez.Device1", "Trusted", true)) return -1;
            const dv *fresh;
            if (ops.bluez_objects(&fresh)) return -1;
            const dv *now = dict_get(dict_get(fresh, path), "org.bluez.Device1");
            if (!truthy(prop(now, "Connected")) &&
                bus_call("org.bluez", path, "org.bluez.Device1", "Connect", "", NULL, 0, 20000, NULL,
                         MODE_GIO, NULL))
                return -1;
        }
    }
    return bluetooth_snapshot_real(out);
}

/* -------------------------------------------------------------------------------- Screencast */

/* next(d for d in outputs if d['name'] != 'eDP-1'), with Python's errors for odd shapes. */
static int randr_wired(const jv *outputs, const jv **wired)
{
    *wired = NULL;
    switch (outputs->t) {
    case J_ARR:
        for (size_t i = 0; i < outputs->n; i++) {
            const jv *d = &outputs->k[i];
            if (d->t == J_OBJ) {
                const jv *name = jget(d, "name");
                if (!name) return fail("'name'");
                if (name->t != J_STR || name->n != 5 || memcmp(name->s, "eDP-1", 5)) {
                    *wired = d;
                    return 0;
                }
            } else if (d->t == J_STR) {
                return fail("string indices must be integers, not 'str'");
            } else if (d->t == J_ARR) {
                return fail("list indices must be integers or slices, not str");
            } else {
                return fail("'%s' object is not subscriptable", py_type(d));
            }
        }
        return 0;
    case J_OBJ: case J_STR:
        return outputs->n ? fail("string indices must be integers, not 'str'") : 0;
    default:
        return fail("'%s' object is not iterable", py_type(outputs));
    }
}

/* The settings path of the P2P device's active connection, if libnm would know it. */
static const char *active_settings_path(const dv *objects, const char *p2p)
{
    const dv *ac = prop_type(object_iface(objects, p2p, NM_DEVICE), "ActiveConnection", "o");
    if (!ac || !strcmp(ac->v.s, "/")) return NULL;
    const dv *conn = prop_type(object_iface(objects, ac->v.s, NM_ACTIVE), "Connection", "o");
    if (!conn || !strcmp(conn->v.s, "/") || !object_iface(objects, conn->v.s, NM_CONNECTION)) return NULL;
    return conn->v.s;
}

/* (setting.get_property('peer') or '').upper() of the wifi-p2p setting. */
static sv peer_of(const dv *settings)
{
    return ascii_upper(prop_text(dict_get(settings, "wifi-p2p"), "peer"));
}

static sv active_peer(const nm_ctx *c)
{
    const char *path = active_settings_path(c->objects, c->p2p);
    dv reply;
    if (!path || nm_call(c, path, NM_CONNECTION, "GetSettings", "", NULL, NM_TIMEOUT, "a{sa{sv}}", &reply))
        return LIT("");
    return peer_of(&reply.v.k[0]);
}

static int cast_snapshot_real(bool scan, snapshot *out)
{
    nm_ctx c;
    if (nm_load(&c)) return -1;
    if (scan && c.p2p) {
        buf b = { 0 };
        size_t at = w_open(&b, '{');
        w_entry_i(&b, "timeout", 8);
        w_close(&b, at, '{');
        int rc = nm_p2p_call(&c, "StartFind", &b);
        buf_free(&b);
        if (rc) return -1;
        ops.sleep(8); /* pump_until(lambda: False, 8, '') */
        if (nm_p2p_call(&c, "StopFind", NULL)) return -1;
        const char *p2p = c.p2p;
        if (nm_load(&c)) return -1; /* libnm's cache followed the scan's signals */
        if (!c.p2p) c.p2p = p2p;
    }
    static const char *const randr[] = { "wlr-randr", "--json", NULL };
    sv text;
    jv outputs;
    const jv *wired;
    if (ops.checked(randr, 5, &text) || json_parse(text, false, &outputs) || randr_wired(&outputs, &wired))
        return -1;
    const dv *state = prop_type(object_iface(c.objects, c.p2p, NM_DEVICE), "State", "u");
    bool active = c.p2p && state && state->v.u == 100;
    sv address = active ? active_peer(&c) : LIT("");
    snapshot s = { .enabled = c.p2p != NULL };
    if (wired) {
        const jv *description = jget(wired, "description");
        buf d = { 0 };
        py_json_str(&d, description ? description : jget(wired, "name"), false);
        const jv *enabled = jget(wired, "enabled");
        snap_add(&s, LIT("@wired"), LIT("HDMI / USB-C"), buf_take(&d), enabled && jtruthy(enabled), true, false);
    }
    snap_add(&s, LIT("@restore"), LIT("Handheld screen"), LIT("Restore display"), false, true, false);
    if (c.p2p) {
        const dv *peers = prop_type(object_iface(c.objects, c.p2p, NM_P2P), "Peers", "ao");
        size_t count = peers ? peers->n : 0, n = 0;
        row *rows = xalloc((count + 1) * sizeof *rows);
        for (size_t i = 0; i < count; i++) {
            const dv *props = object_iface(c.objects, peers->v.k[i].v.s, NM_PEER);
            if (!props) continue;
            sv name = prop_text(props, "Name"), hw = prop_text(props, "HwAddress");
            sv label = name.n ? name : hw;
            bool connected = active && sveq(ascii_upper(hw), address);
            buf id = { 0 };
            buf_puts(&id, "peer:");
            buf_putsv(&id, hw);
            rows[n] = (row){ .it = { buf_take(&id), label, connected ? LIT("CONNECTED") : LIT("MIRACAST"), connected, false, false, 0 },
                             .text = casefold(label), .order = n };
            n++;
        }
        rows_sorted_into(&s, rows, n);
    }
    if (active) snap_add(&s, LIT("@stop"), LIT("Stop wireless cast"), LIT(""), true, false, false);
    s.status = active ? LIT("CASTING") : wired ? LIT("HDMI") : LIT("No display connected");
    *out = s;
    return 0;
}

static int cast_refresh(snapshot *out) { return ops.cast_snapshot(false, out); }

static int cast_action_real(const request *rq, snapshot *out)
{
    static const char *const restore[] = { BIN "/claw-screencast-backend", "restore", NULL };
    static const char *const stop[] = { BIN "/claw-screencast-backend", "stop", NULL };
    static const char *const external[] = { BIN "/claw-display-output", "external", NULL };
    if (rq->op == OP_SCAN) return ops.cast_snapshot(true, out);
    if (rq->op == OP_CONNECT || rq->op == OP_DISCONNECT) {
        int rc;
        if (sveqz(rq->id, "@wired")) {
            rc = rq->op == OP_DISCONNECT ? ops.checked(restore, 25, NULL) : ops.checked(external, 15, NULL);
        } else if (sveqz(rq->id, "@restore")) {
            rc = ops.checked(restore, 25, NULL);
        } else if (sveqz(rq->id, "@stop") || rq->op == OP_DISCONNECT) {
            rc = ops.checked(stop, 25, NULL);
        } else {
            snapshot now;
            const item *found = NULL;
            if (ops.cast_snapshot(false, &now)) return -1;
            for (size_t i = 0; i < now.n && !found && svpre(rq->id, "peer:"); i++)
                if (sveq(now.items[i].id, rq->id)) found = &now.items[i];
            if (!found) return fail("Display unavailable; scan again");
            const char *connect[] = { BIN "/claw-screencast-backend", "connect",
                                      sdup(found->label.p, found->label.n), NULL };
            rc = ops.checked(connect, 70, NULL);
            if (rc) { /* stop the stream and audio, then report the connect failure */
                sv error = g_err;
                (void)ops.checked(stop, 25, NULL);
                g_err = error;
            }
        }
        if (rc) return -1;
    }
    return ops.cast_snapshot(false, out);
}

/* ------------------------------------------------------------------------------- protocol */

static const char *const KINDS[] = { "Wifi", "Bluetooth", "Cast", "Lanes" };
static const char *const OPERATIONS[] = { "Refresh", "Scan", "Toggle", "Connect", "Disconnect", "Forget" };

static int request_text(const jv *root, const char *key, sv *out)
{
    const jv *v = jget(root, key);
    *out = LIT("");
    if (!v) return 0;
    if (v->t != J_STR) return -1; /* the protocol only carries strings */
    *out = u8_head((sv){ v->s, v->n }, FIELD_LIMIT);
    return 0;
}

/* json.loads(raw) and validate(); -1 means "Invalid panel request". */
static int parse_request(const char *raw, size_t n, request *rq)
{
    jv root;
    if (n >= 3 && !memcmp(raw, "\xEF\xBB\xBF", 3)) { /* utf-8-sig */
        raw += 3;
        n -= 3;
    }
    if (!u8_valid(raw, n) || json_parse((sv){ raw, n }, true, &root) || root.t != J_OBJ) return -1;
    const jv *kind = jget(&root, "kind"), *op = jget(&root, "operation");
    rq->kind = rq->op = -1;
    for (int i = 0; i < KIND_COUNT; i++)
        if (kind && kind->t == J_STR && sveqz((sv){ kind->s, kind->n }, KINDS[i])) rq->kind = i;
    for (int i = 0; i < 6; i++)
        if (op && op->t == J_STR && sveqz((sv){ op->s, op->n }, OPERATIONS[i])) rq->op = i;
    if (rq->kind < 0 || rq->op < 0) return -1;
    sv link;
    if (request_text(&root, "id", &rq->id) || request_text(&root, "name", &rq->name) ||
        request_text(&root, "secret", &rq->secret) || request_text(&root, "link", &link))
        return -1;
    rq->link = 0; /* "", or "1".."3" for the Wi-Fi card */
    if (link.n > 1 || (link.n && (link.p[0] < '1' || link.p[0] > '0' + MAX_LINKS))) return -1;
    if (link.n) rq->link = link.p[0] - '0';
    return 0;
}

static void perform(const request *rq, snapshot *result)
{
    snapshot s;
    int rc = rq->op == OP_REFRESH ? ops.snapshot[rq->kind](&s) : ops.action[rq->kind](rq, &s);
    if (!rc) {
        s.error = LIT("");
        *result = s;
        return;
    }
    sv message = g_err;
    if (rq->secret.n) message = replace_all(message, rq->secret, LIT("[redacted]"));
    if (ops.snapshot[rq->kind](&s)) s = (snapshot){ .enabled = false, .status = LIT("Unavailable") };
    message = u8_head(message, ERROR_LIMIT);
    s.error = message.n ? message : LIT("Action failed");
    if ((rq->kind == WIFI || rq->kind == LANES) && rq->op == OP_CONNECT)
        for (size_t i = 0; i < s.n; i++)
            if (sveq(s.items[i].id, rq->id)) s.items[i].needs_secret = true;
    *result = s;
}

static int encode(const snapshot *s, buf *out)
{
    buf_puts(out, s->enabled ? "STATE\t1\t" : "STATE\t0\t");
    if (quote(out, s->status)) return -1;
    buf_putc(out, '\t');
    if (quote(out, s->error)) return -1;
    bool cards = s->adapters > 1; /* the Wi-Fi card fields only with more than one card */
    if (cards) buf_printf(out, "\t%d", s->adapters);
    buf_putc(out, '\n');
    for (size_t i = 0; i < s->n && i < ITEM_LIMIT; i++) {
        const item *it = &s->items[i];
        buf_puts(out, "ITEM\t");
        if (quote(out, it->id)) return -1;
        buf_putc(out, '\t');
        if (quote(out, it->label)) return -1;
        buf_putc(out, '\t');
        if (quote(out, it->detail)) return -1;
        buf_printf(out, "\t%d\t%d\t%d", it->connected, it->remembered, it->needs_secret);
        if (cards) buf_printf(out, "\t%d", it->links);
        buf_putc(out, '\n');
    }
    return 0;
}

static struct panel_ops ops = {
    .snapshot = { wifi_snapshot_real, bluetooth_snapshot_real, cast_refresh, lanes_snapshot_real },
    .action = { wifi_action_real, bluetooth_action_real, cast_action_real, lanes_action_real },
    .cast_snapshot = cast_snapshot_real,
    .checked = checked_real,
    .checked_input = checked_input_real,
    .bluez_objects = bluez_objects_real,
    .agent_spawn = agent_spawn_real,
    .agent_running = agent_running_real,
    .agent_signal = agent_signal_real,
    .agent_wait = agent_wait_real,
    .monotonic = monotonic_real,
    .sleep = sleep_real,
};

static int panels_main(void)
{
    static char raw[REQUEST_LIMIT + 1];
    size_t n = 0;
    request rq;
    snapshot s;
    buf out = { 0 };
    int status = 1;
    signal(SIGPIPE, SIG_IGN); /* like CPython; children get the default back */
    signal(SIGXFSZ, SIG_IGN);
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0); /* no core dump or same-user ptrace of the password */
    while (n < sizeof raw) {
        ssize_t k = read(STDIN_FILENO, raw + n, sizeof raw - n);
        if (k > 0) n += (size_t)k;
        else if (k == 0) break;
        else if (errno != EINTR) {
            n = sizeof raw; /* unreadable input is invalid input */
            break;
        }
    }
    if (n <= REQUEST_LIMIT && !parse_request(raw, n, &rq)) {
        perform(&rq, &s);
        if (!encode(&s, &out)) {
            write_all(STDOUT_FILENO, out.p, out.n);
            status = 0;
        }
    }
    if (status) write_all(STDOUT_FILENO, INVALID, sizeof INVALID - 1);
    buf_free(&out);
    explicit_bzero(raw, sizeof raw);
    arena_wipe();
    bus_close();
    buf_free(&bus.in);
    return status;
}

#ifndef CLAW_PANELS_TEST
int main(void) { return panels_main(); }
#endif
