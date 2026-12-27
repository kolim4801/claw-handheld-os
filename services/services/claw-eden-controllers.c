/*
 * claw-eden-controllers - configure Eden controller slots from connected SDL
 * gamepads before a Switch game starts.
 *
 * C17 rewrite of claw-eden-controllers.py with the same CLI, output, files
 * and exit codes:
 *
 *   claw-eden-controllers [-h] [--config CONFIG] [--dry-run]
 *
 * It prints the discovered pads as JSON, rewrites the controller keys of
 * Eden's qt-config.ini and keeps a one-time backup next to it.
 *
 * SDL2 is loaded at run time with dlopen("libSDL2-2.0.so.0") exactly like the
 * former ctypes code, so the program links against libc only.
 *
 * Paths: the default config is $CLAW_HOME/.config/eden/qt-config.ini, where
 * CLAW_HOME defaults to /home/claw (tests point it at a fixture tree).
 *
 * This file also carries the small shared helper layer (Python-compatible
 * error reporting, sys.stdout semantics, path and file helpers, a strict
 * UTF-8 decoder and a faithful port of the argparse subset the helpers use,
 * including its COLUMNS-aware usage and help layout).  The other game
 * helpers include it with CLAW_EDEN_NO_MAIN defined.
 *
 * Test hook: CLAW_HOME replaces /home/claw as the root of every path.
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-eden-controllers claw-eden-controllers.c
 */
#ifndef CLAW_EDEN_CONTROLLERS_C
#define CLAW_EDEN_CONTROLLERS_C

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define CLAW_FN static __attribute__((unused))
#define CLAW_HOME_DEFAULT "/home/claw"

/* ======================================================================== */
/* Growable byte buffer                                                     */
/* ======================================================================== */

typedef struct {
    char *data;
    size_t len, cap;
} claw_buf;

CLAW_FN _Noreturn void claw_oom(void)
{
    fputs("MemoryError\n", stderr);
    exit(1);
}

CLAW_FN void *claw_xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p)
        claw_oom();
    return p;
}

CLAW_FN void *claw_xrealloc(void *old, size_t n)
{
    void *p = realloc(old, n ? n : 1);
    if (!p)
        claw_oom();
    return p;
}

CLAW_FN void claw_buf_reserve(claw_buf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->len + extra + 1) {
        if (cap > SIZE_MAX / 2)
            claw_oom();
        cap *= 2;
    }
    b->data = claw_xrealloc(b->data, cap);
    b->cap = cap;
    b->data[b->len] = '\0';
}

CLAW_FN void claw_buf_add(claw_buf *b, const void *p, size_t n)
{
    claw_buf_reserve(b, n);
    if (n)
        memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = '\0';
}

CLAW_FN void claw_buf_puts(claw_buf *b, const char *s) { claw_buf_add(b, s, strlen(s)); }

CLAW_FN void claw_buf_putc(claw_buf *b, char c) { claw_buf_add(b, &c, 1); }

CLAW_FN void claw_buf_vprintf(claw_buf *b, const char *fmt, va_list ap)
{
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0)
        return;
    claw_buf_reserve(b, (size_t)n);
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
}

CLAW_FN __attribute__((format(printf, 2, 3))) void claw_buf_printf(claw_buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    claw_buf_vprintf(b, fmt, ap);
    va_end(ap);
}

/* Returns the (always NUL terminated) contents and resets the buffer. */
CLAW_FN char *claw_buf_take(claw_buf *b)
{
    if (!b->data)
        claw_buf_reserve(b, 0);
    char *p = b->data;
    b->data = NULL;
    b->len = b->cap = 0;
    return p;
}

CLAW_FN void claw_buf_free(claw_buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

CLAW_FN char *claw_strndup(const char *s, size_t n)
{
    char *p = claw_xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

CLAW_FN char *claw_strdup(const char *s) { return claw_strndup(s, strlen(s)); }

CLAW_FN __attribute__((format(printf, 1, 2))) char *claw_sprintf(const char *fmt, ...)
{
    claw_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    claw_buf_vprintf(&b, fmt, ap);
    va_end(ap);
    return claw_buf_take(&b);
}

/* ======================================================================== */
/* Strict UTF-8 decoding and Python str semantics                           */
/* ======================================================================== */

/* Decodes one code point like CPython's strict UTF-8 decoder.  Returns the
 * sequence length, or 0 for an error with *reason and *badlen describing the
 * invalid range exactly as UnicodeDecodeError reports it. */
CLAW_FN size_t claw_utf8_next(const unsigned char *s, size_t n, uint32_t *cp, const char **reason,
                               size_t *badlen)
{
    unsigned c = s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    size_t need;
    unsigned lo = 0x80, hi = 0xBF;
    if (c < 0xC2) {
        *reason = "invalid start byte";
        *badlen = 1;
        return 0;
    } else if (c < 0xE0) {
        need = 2;
        *cp = c & 0x1F;
    } else if (c < 0xF0) {
        need = 3;
        *cp = c & 0x0F;
        if (c == 0xE0)
            lo = 0xA0;
        else if (c == 0xED)
            hi = 0x9F;
    } else if (c < 0xF5) {
        need = 4;
        *cp = c & 0x07;
        if (c == 0xF0)
            lo = 0x90;
        else if (c == 0xF4)
            hi = 0x8F;
    } else {
        *reason = "invalid start byte";
        *badlen = 1;
        return 0;
    }
    for (size_t k = 1; k < need; k++) {
        if (k >= n) {
            *reason = "unexpected end of data";
            *badlen = n;
            return 0;
        }
        unsigned d = s[k];
        unsigned l = k == 1 ? lo : 0x80, h = k == 1 ? hi : 0xBF;
        if (d < l || d > h) {
            *reason = "invalid continuation byte";
            *badlen = k;
            return 0;
        }
        *cp = (*cp << 6) | (d & 0x3F);
    }
    return need;
}

/* Decodes one code point of text already known to be valid UTF-8. */
CLAW_FN size_t claw_utf8_cp(const char *s, size_t n, uint32_t *cp)
{
    const char *reason;
    size_t bad;
    size_t len = claw_utf8_next((const unsigned char *)s, n, cp, &reason, &bad);
    if (!len) {
        *cp = 0xFFFD;
        return 1;
    }
    return len;
}

/* Start offset of the code point that ends at s[end]. */
CLAW_FN size_t claw_utf8_prev(const char *s, size_t end)
{
    size_t i = end - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80 && end - i < 4)
        i--;
    return i;
}

/* str.isspace() */
CLAW_FN bool claw_py_isspace(uint32_t c)
{
    return (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20) || c == 0x85 || c == 0xA0 ||
           c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

/* Line boundaries recognised by str.splitlines() (\r\n handled by callers). */
CLAW_FN bool claw_py_linebreak(uint32_t c)
{
    return c == '\n' || c == '\r' || c == 0x0B || c == 0x0C || c == 0x1C || c == 0x1D ||
           c == 0x1E || c == 0x85 || c == 0x2028 || c == 0x2029;
}

/* str.strip() on valid UTF-8: returns the [*start, *end) span. */
CLAW_FN void claw_py_strip_span(const char *s, size_t n, size_t *start, size_t *end)
{
    size_t a = 0, b = n;
    while (a < b) {
        uint32_t cp;
        size_t l = claw_utf8_cp(s + a, b - a, &cp);
        if (!claw_py_isspace(cp))
            break;
        a += l;
    }
    while (b > a) {
        size_t p = claw_utf8_prev(s, b);
        uint32_t cp;
        claw_utf8_cp(s + p, b - p, &cp);
        if (!claw_py_isspace(cp))
            break;
        b = p;
    }
    *start = a;
    *end = b;
}

/* ======================================================================== */
/* Python compatible exceptions                                             */
/* ======================================================================== */

enum {
    CLAW_E_NONE,
    CLAW_E_OS,         /* OSError and subclasses */
    CLAW_E_RUNTIME,    /* RuntimeError */
    CLAW_E_SUBPROCESS, /* subprocess.SubprocessError family */
    CLAW_E_VALUE,      /* ValueError and subclasses */
    CLAW_E_SYSTEMEXIT, /* SystemExit */
    CLAW_E_OTHER,
};

typedef struct {
    int kind;
    int code; /* errno for OSError, exit code for SystemExit without text */
    char type[48];
    char msg[8192];
} claw_error;

static claw_error claw_err;

CLAW_FN int claw_raisev(int kind, const char *type, const char *fmt, va_list ap)
{
    claw_err.kind = kind;
    claw_err.code = 0;
    snprintf(claw_err.type, sizeof claw_err.type, "%s", type);
    vsnprintf(claw_err.msg, sizeof claw_err.msg, fmt, ap);
    return -1;
}

CLAW_FN __attribute__((format(printf, 3, 4))) int claw_raise(int kind, const char *type, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    claw_raisev(kind, type, fmt, ap);
    va_end(ap);
    return -1;
}

/* Python's repr() of a str (filenames decode with surrogateescape). */
CLAW_FN void claw_repr_n(claw_buf *b, const char *s, size_t n)
{
    bool sq = memchr(s, '\'', n) != NULL, dq = memchr(s, '"', n) != NULL;
    char q = (sq && !dq) ? '"' : '\'';
    claw_buf_putc(b, q);
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            if (c == (unsigned char)q || c == '\\') {
                claw_buf_putc(b, '\\');
                claw_buf_putc(b, (char)c);
            } else if (c == '\t') {
                claw_buf_puts(b, "\\t");
            } else if (c == '\n') {
                claw_buf_puts(b, "\\n");
            } else if (c == '\r') {
                claw_buf_puts(b, "\\r");
            } else if (c < 0x20 || c == 0x7F) {
                claw_buf_printf(b, "\\x%02x", c);
            } else {
                claw_buf_putc(b, (char)c);
            }
            i++;
            continue;
        }
        uint32_t cp;
        const char *reason;
        size_t bad;
        size_t len = claw_utf8_next((const unsigned char *)s + i, n - i, &cp, &reason, &bad);
        if (!len) {
            claw_buf_printf(b, "\\udc%02x", c);
            i++;
            continue;
        }
        bool printable = !(cp <= 0xA0 || cp == 0xAD || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200F) ||
                           (cp >= 0x2028 && cp <= 0x202F) || (cp >= 0x205F && cp <= 0x206F) ||
                           cp == 0x3000 || cp == 0xFEFF || (cp >= 0xE000 && cp <= 0xF8FF) ||
                           (cp >= 0xFFF9 && cp <= 0xFFFB));
        if (printable)
            claw_buf_add(b, s + i, len);
        else if (cp <= 0xFF)
            claw_buf_printf(b, "\\x%02x", (unsigned)cp);
        else
            claw_buf_printf(b, "\\u%04x", (unsigned)cp);
        i += len;
    }
    claw_buf_putc(b, q);
}

CLAW_FN void claw_repr(claw_buf *b, const char *s) { claw_repr_n(b, s, strlen(s)); }

CLAW_FN char *claw_repr_str(const char *s)
{
    claw_buf b = {0};
    claw_repr(&b, s);
    return claw_buf_take(&b);
}

CLAW_FN const char *claw_errno_type(int e)
{
    switch (e) {
    case EAGAIN:
    case EALREADY:
    case EINPROGRESS:
        return "BlockingIOError";
    case ECHILD:
        return "ChildProcessError";
    case EPIPE:
    case ESHUTDOWN:
        return "BrokenPipeError";
    case ECONNABORTED:
        return "ConnectionAbortedError";
    case ECONNREFUSED:
        return "ConnectionRefusedError";
    case ECONNRESET:
        return "ConnectionResetError";
    case EEXIST:
        return "FileExistsError";
    case ENOENT:
        return "FileNotFoundError";
    case EISDIR:
        return "IsADirectoryError";
    case ENOTDIR:
        return "NotADirectoryError";
    case EINTR:
        return "InterruptedError";
    case EACCES:
    case EPERM:
        return "PermissionError";
    case ESRCH:
        return "ProcessLookupError";
    case ETIMEDOUT:
        return "TimeoutError";
    default:
        return "OSError";
    }
}

/* OSError(errno, strerror, filename[, filename2]) */
CLAW_FN int claw_raise_errno2(int e, const char *path, const char *path2)
{
    claw_buf b = {0};
    claw_buf_printf(&b, "[Errno %d] %s", e, strerror(e));
    if (path) {
        claw_buf_puts(&b, ": ");
        claw_repr(&b, path);
        if (path2) {
            claw_buf_puts(&b, " -> ");
            claw_repr(&b, path2);
        }
    }
    claw_raise(CLAW_E_OS, claw_errno_type(e), "%s", b.data);
    claw_err.code = e;
    claw_buf_free(&b);
    return -1;
}

CLAW_FN int claw_raise_errno(int e, const char *path) { return claw_raise_errno2(e, path, NULL); }

CLAW_FN int claw_raise_decode(const char *data, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        const char *reason;
        size_t bad;
        size_t len = claw_utf8_next((const unsigned char *)data + i, n - i, &cp, &reason, &bad);
        if (len) {
            i += len;
            continue;
        }
        if (bad <= 1)
            return claw_raise(CLAW_E_VALUE, "UnicodeDecodeError",
                              "'utf-8' codec can't decode byte 0x%02x in position %zu: %s",
                              (unsigned char)data[i], i, reason);
        return claw_raise(CLAW_E_VALUE, "UnicodeDecodeError",
                          "'utf-8' codec can't decode bytes in position %zu-%zu: %s", i, i + bad - 1,
                          reason);
    }
    return 0;
}

/* Strict UTF-8 check (bytes.decode()); raises UnicodeDecodeError. */
CLAW_FN int claw_utf8_check(const char *data, size_t n) { return claw_raise_decode(data, n); }

CLAW_FN int claw_system_exit_msg(const char *msg)
{
    claw_raise(CLAW_E_SYSTEMEXIT, "SystemExit", "%s", msg);
    claw_err.code = 1;
    return -1;
}

/* What the interpreter did with an exception that reached the top level:
 * SystemExit prints its text (or exits with its code); everything else
 * prints the final traceback line and exits with status 1. */
CLAW_FN int claw_report_error(void)
{
    /* stdout stays buffered like Python's: in a combined log the error
     * text precedes output that was still buffered at exit. */
    if (claw_err.kind == CLAW_E_SYSTEMEXIT) {
        if (claw_err.msg[0]) {
            fprintf(stderr, "%s\n", claw_err.msg);
            return 1;
        }
        return claw_err.code;
    }
    if (claw_err.msg[0])
        fprintf(stderr, "%s: %s\n", claw_err.type, claw_err.msg);
    else
        fprintf(stderr, "%s\n", claw_err.type);
    return 1;
}

/* ======================================================================== */
/* sys.stdout                                                               */
/* ======================================================================== */

static bool claw_stdout_closed; /* sys.stdout is None: descriptor 1 was closed at startup */
static int claw_stdout_errno;   /* errno of the first failed write; the final flush fails again */

/* What the interpreter did before the script ran: SIGPIPE and SIGXFSZ are ignored (writes fail
 * with EPIPE/EFBIG instead of killing the process) and a closed descriptor 1 means no stdout. */
CLAW_FN void claw_runtime_init(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGXFSZ, SIG_IGN);
    claw_stdout_closed = fcntl(STDOUT_FILENO, F_GETFD) < 0;
}

/* print(text, end="", flush=flush): an OSError is raised when the write fails. */
CLAW_FN int claw_print(const char *text, size_t n, bool flush)
{
    if (claw_stdout_closed)
        return 0;
    errno = 0;
    if ((n && fwrite(text, 1, n, stdout) != n) || (flush && fflush(stdout))) {
        int e = errno ? errno : EIO;
        if (!claw_stdout_errno)
            claw_stdout_errno = e;
        return claw_raise_errno(e, NULL);
    }
    return 0;
}

/* The exit status after the interpreter's final flush of sys.stdout: 120 when it fails. */
CLAW_FN int claw_exit_status(int rc)
{
    if (claw_stdout_closed)
        return rc;
    errno = 0;
    if (fflush(stdout) || claw_stdout_errno) {
        int e = claw_stdout_errno ? claw_stdout_errno : errno;
        fprintf(stderr, "Exception ignored while flushing sys.stdout:\n%s: [Errno %d] %s\n", claw_errno_type(e), e,
                strerror(e));
        return 120;
    }
    return rc;
}

/* ======================================================================== */
/* Paths (pathlib.PurePosixPath semantics)                                  */
/* ======================================================================== */

CLAW_FN const char *claw_home(void)
{
    const char *home = getenv("CLAW_HOME");
    return home && *home ? home : CLAW_HOME_DEFAULT;
}

/* str(Path(p)): collapse separators, drop "." components and trailing "/". */
CLAW_FN char *claw_path_norm(const char *p)
{
    claw_buf b = {0};
    size_t i = 0, n = strlen(p);
    if (n && p[0] == '/') {
        if (n >= 2 && p[1] == '/' && (n == 2 || p[2] != '/'))
            claw_buf_puts(&b, "//");
        else
            claw_buf_putc(&b, '/');
    }
    size_t root = b.len;
    while (i < n) {
        while (i < n && p[i] == '/')
            i++;
        size_t s = i;
        while (i < n && p[i] != '/')
            i++;
        if (i == s || (i - s == 1 && p[s] == '.'))
            continue;
        if (b.len > root)
            claw_buf_putc(&b, '/');
        claw_buf_add(&b, p + s, i - s);
    }
    if (!b.len)
        claw_buf_putc(&b, '.');
    return claw_buf_take(&b);
}

CLAW_FN char *claw_path_join(const char *a, const char *b)
{
    if (b[0] == '/')
        return claw_path_norm(b);
    char *raw = claw_sprintf("%s/%s", a, b);
    char *out = claw_path_norm(raw);
    free(raw);
    return out;
}

CLAW_FN char *claw_home_path(const char *rel)
{
    char *home = claw_path_norm(claw_home());
    char *p = claw_path_join(home, rel);
    free(home);
    return p;
}

/* Path.name of a normalised path */
CLAW_FN const char *claw_path_name(const char *p)
{
    const char *slash = strrchr(p, '/');
    const char *name = slash ? slash + 1 : p;
    if (!strcmp(name, "."))
        return "";
    return name;
}

/* Path.parent of a normalised path */
CLAW_FN char *claw_path_parent(const char *p)
{
    const char *slash = strrchr(p, '/');
    if (!slash)
        return claw_strdup(".");
    if (!slash[1])
        return claw_strdup(p); /* "/" or "//" */
    size_t root = (p[0] == '/') ? ((p[1] == '/' && p[2] != '/') ? 2 : 1) : 0;
    size_t len = (size_t)(slash - p);
    if (len < root)
        len = root;
    return claw_strndup(p, len);
}

/* Path.stem (Python 3.14) */
CLAW_FN char *claw_path_stem(const char *p)
{
    const char *name = claw_path_name(p);
    const char *dot = strrchr(name, '.');
    if (dot) {
        for (const char *c = name; c < dot; c++)
            if (*c != '.')
                return claw_strndup(name, (size_t)(dot - name));
    }
    return claw_strdup(name);
}

/* Path.suffix (Python 3.14) */
CLAW_FN const char *claw_path_suffix(const char *p)
{
    const char *name = claw_path_name(p);
    while (*name == '.')
        name++;
    const char *dot = strrchr(name, '.');
    return dot ? dot : "";
}

/* Path.with_name */
CLAW_FN char *claw_path_with_name(const char *p, const char *name)
{
    char *parent = claw_path_parent(p);
    char *out = (!strcmp(parent, ".") && !strchr(p, '/')) ? claw_strdup(name) : claw_path_join(parent, name);
    free(parent);
    return out;
}

/* Path.with_suffix; raises ValueError for an empty stem like pathlib. */
CLAW_FN char *claw_path_with_suffix(const char *p, const char *suffix)
{
    char *stem = claw_path_stem(p);
    if (!*stem) {
        free(stem);
        claw_buf b = {0};
        claw_buf_puts(&b, "PosixPath(");
        claw_repr(&b, p);
        claw_buf_puts(&b, ") has an empty name");
        claw_raise(CLAW_E_VALUE, "ValueError", "%s", b.data);
        claw_buf_free(&b);
        return NULL;
    }
    char *name = claw_sprintf("%s%s", stem, suffix);
    char *out = claw_path_with_name(p, name);
    free(stem);
    free(name);
    return out;
}

/* ======================================================================== */
/* Files                                                                    */
/* ======================================================================== */

CLAW_FN bool claw_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

CLAW_FN bool claw_isdir(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Path.read_bytes() */
CLAW_FN int claw_read_bytes(const char *path, char **out, size_t *outlen)
{
    *out = NULL;
    *outlen = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return claw_raise_errno(errno, path);
    claw_buf b = {0};
    for (;;) {
        claw_buf_reserve(&b, 65536);
        ssize_t r = read(fd, b.data + b.len, b.cap - b.len - 1);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(fd);
            claw_buf_free(&b);
            return claw_raise_errno(e, path);
        }
        if (!r)
            break;
        b.len += (size_t)r;
    }
    close(fd);
    b.data[b.len] = '\0';
    *outlen = b.len;
    *out = claw_buf_take(&b);
    return 0;
}

/* Universal newlines: "\r\n" and "\r" become "\n" (in place). */
CLAW_FN size_t claw_translate_newlines(char *s, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\r') {
            s[o++] = '\n';
            if (i + 1 < n && s[i + 1] == '\n')
                i++;
        } else {
            s[o++] = s[i];
        }
    }
    s[o] = '\0';
    return o;
}

/* Path.read_text(): strict UTF-8 plus universal newlines. */
CLAW_FN int claw_read_text(const char *path, char **out, size_t *outlen)
{
    char *data;
    size_t n;
    if (claw_read_bytes(path, &data, &n))
        return -1;
    if (claw_utf8_check(data, n)) {
        free(data);
        return -1;
    }
    *outlen = claw_translate_newlines(data, n);
    *out = data;
    return 0;
}

CLAW_FN int claw_write_all(int fd, const char *data, size_t n)
{
    while (n) {
        ssize_t w = write(fd, data, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        data += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Path.mkdir(parents=..., exist_ok=...) */
CLAW_FN int claw_mkdir(const char *path, bool parents, bool exist_ok)
{
    if (mkdir(path, 0777) == 0)
        return 0;
    int e = errno;
    if (e == ENOENT) {
        char *parent = claw_path_parent(path);
        if (!parents || !strcmp(parent, path)) {
            free(parent);
            return claw_raise_errno(e, path);
        }
        int r = claw_mkdir(parent, true, true);
        free(parent);
        if (r)
            return r;
        return claw_mkdir(path, false, exist_ok);
    }
    if (!exist_ok || !claw_isdir(path))
        return claw_raise_errno(e, path);
    return 0;
}

/* shutil.copy2(src, dst): contents, timestamps, xattrs and mode. */
CLAW_FN int claw_copy2(const char *src, const char *dst_in)
{
    char *dst = claw_isdir(dst_in) ? claw_path_join(dst_in, claw_path_name(src)) : claw_strdup(dst_in);
    int rc = -1, in = -1, out = -1;
    struct stat ss, ds;
    char *names = NULL, *value = NULL;
    if (stat(src, &ss) == 0 && stat(dst, &ds) == 0 && ss.st_dev == ds.st_dev && ss.st_ino == ds.st_ino) {
        claw_buf b = {0};
        claw_buf_puts(&b, "PosixPath(");
        claw_repr(&b, src);
        claw_buf_puts(&b, ") and PosixPath(");
        claw_repr(&b, dst);
        claw_buf_puts(&b, ") are the same file");
        claw_raise(CLAW_E_OS, "shutil.SameFileError", "%s", b.data);
        claw_buf_free(&b);
        goto out;
    }
    const char *both[2] = {src, dst};
    for (int i = 0; i < 2; i++) {
        struct stat st;
        if (stat(both[i], &st) == 0 && S_ISFIFO(st.st_mode)) {
            claw_raise(CLAW_E_OS, "shutil.SpecialFileError", "`%s` is a named pipe", both[i]);
            goto out;
        }
    }
    in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        claw_raise_errno(errno, src);
        goto out;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (out < 0) {
        int e = errno;
        if (e == EISDIR && !claw_exists(dst))
            claw_raise(CLAW_E_OS, "FileNotFoundError", "Directory does not exist: %s", dst);
        else
            claw_raise_errno(e, dst);
        goto out;
    }
    char chunk[65536];
    for (;;) {
        ssize_t r = read(in, chunk, sizeof chunk);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            claw_raise_errno2(errno, src, dst);
            goto out;
        }
        if (!r)
            break;
        if (claw_write_all(out, chunk, (size_t)r)) {
            claw_raise_errno2(errno, src, dst);
            goto out;
        }
    }
    if (close(out)) {
        out = -1;
        claw_raise_errno(errno, NULL);
        goto out;
    }
    out = -1;
    close(in);
    in = -1;
    /* copystat */
    if (stat(src, &ss)) {
        claw_raise_errno(errno, src);
        goto out;
    }
    struct timespec ts[2] = {ss.st_atim, ss.st_mtim};
    if (utimensat(AT_FDCWD, dst, ts, 0)) {
        claw_raise_errno(errno, dst);
        goto out;
    }
    ssize_t nl = listxattr(src, NULL, 0);
    if (nl > 0) {
        names = claw_xmalloc((size_t)nl);
        nl = listxattr(src, names, (size_t)nl);
    }
    if (nl < 0) {
        int e = errno;
        if (e != ENOTSUP && e != ENODATA && e != EINVAL) {
            claw_raise_errno(e, src);
            goto out;
        }
        nl = 0;
    }
    for (ssize_t off = 0; off < nl; off += (ssize_t)strlen(names + off) + 1) {
        const char *name = names + off;
        ssize_t vl = getxattr(src, name, NULL, 0);
        int e = 0;
        if (vl >= 0) {
            value = claw_xrealloc(value, (size_t)vl);
            vl = getxattr(src, name, value, (size_t)vl);
        }
        if (vl < 0)
            e = errno;
        else if (setxattr(dst, name, value, (size_t)vl, 0))
            e = errno;
        if (e && e != EPERM && e != ENOTSUP && e != ENODATA && e != EINVAL && e != EACCES) {
            claw_raise_errno(e, vl < 0 ? src : dst);
            goto out;
        }
    }
    if (chmod(dst, ss.st_mode & 07777)) {
        claw_raise_errno(errno, dst);
        goto out;
    }
    rc = 0;
out:
    if (in >= 0)
        close(in);
    if (out >= 0)
        close(out);
    free(names);
    free(value);
    free(dst);
    return rc;
}

/* tempfile.NamedTemporaryFile(mode="w", dir=dir, delete=False) holding data:
 * a fresh 0600 file "tmp" + 8 random [a-z0-9_] characters, created with
 * O_EXCL|O_NOFOLLOW like tempfile, then written and fsynced. */
CLAW_FN int claw_write_named_temp(const char *dir, const char *data, size_t n, char **tmp_out)
{
    static const char chars[] = "abcdefghijklmnopqrstuvwxyz0123456789_";
    char *tmp = NULL;
    int fd = -1;
    for (int attempt = 0; attempt < 10000; attempt++) {
        char name[12] = "tmp";
        for (int i = 3; i < 11; i++)
            name[i] = chars[arc4random_uniform(sizeof chars - 1)];
        name[11] = '\0';
        free(tmp);
        tmp = claw_sprintf("%s/%s", dir, name);
        fd = open(tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST)
            break;
    }
    if (fd < 0) {
        claw_raise_errno(errno == EEXIST ? EEXIST : errno, tmp);
        free(tmp);
        return -1;
    }
    if (claw_write_all(fd, data, n) || fsync(fd)) {
        claw_raise_errno(errno, NULL);
        close(fd);
        unlink(tmp);
        free(tmp);
        return -1;
    }
    if (close(fd)) {
        claw_raise_errno(errno, NULL);
        unlink(tmp);
        free(tmp);
        return -1;
    }
    *tmp_out = tmp;
    return 0;
}

/* os.replace(src, dst) */
CLAW_FN int claw_replace(const char *src, const char *dst)
{
    if (rename(src, dst))
        return claw_raise_errno2(errno, src, dst);
    return 0;
}

/* ======================================================================== */
/* JSON string output (json.dumps, ensure_ascii=True)                       */
/* ======================================================================== */

CLAW_FN void claw_json_string(claw_buf *b, const char *s, size_t n)
{
    claw_buf_putc(b, '"');
    size_t i = 0;
    while (i < n) {
        uint32_t cp;
        size_t l = claw_utf8_cp(s + i, n - i, &cp);
        i += l;
        switch (cp) {
        case '"':
            claw_buf_puts(b, "\\\"");
            break;
        case '\\':
            claw_buf_puts(b, "\\\\");
            break;
        case '\b':
            claw_buf_puts(b, "\\b");
            break;
        case '\f':
            claw_buf_puts(b, "\\f");
            break;
        case '\n':
            claw_buf_puts(b, "\\n");
            break;
        case '\r':
            claw_buf_puts(b, "\\r");
            break;
        case '\t':
            claw_buf_puts(b, "\\t");
            break;
        default:
            if (cp >= 0x20 && cp < 0x7F) {
                claw_buf_putc(b, (char)cp);
            } else if (cp > 0xFFFF) {
                uint32_t v = cp - 0x10000;
                claw_buf_printf(b, "\\u%04x\\u%04x", (unsigned)(0xD800 | (v >> 10)), (unsigned)(0xDC00 | (v & 0x3FF)));
            } else {
                claw_buf_printf(b, "\\u%04x", (unsigned)cp);
            }
        }
    }
    claw_buf_putc(b, '"');
}

/* ======================================================================== */
/* argparse subset (help, store_true, single-value options, one positional) */
/* ======================================================================== */

enum { CLAW_AP_HELP, CLAW_AP_FLAG, CLAW_AP_VALUE };

typedef struct {
    const char *strings[2]; /* option strings in registration order */
    int kind;
    bool flag;
    const char *value;
    const char *metavar; /* CLAW_AP_VALUE: the argument's name in usage and help */
} claw_ap_opt;

typedef struct {
    const char *prog;
    claw_ap_opt *opts;
    size_t nopts;
    const char *pos_name; /* NULL: no positional */
    const char *const *choices;
    const char *pos_value;
} claw_ap;

enum { CLAW_AP_SEP_NONE, CLAW_AP_SEP_EQ, CLAW_AP_SEP_EMPTY };

typedef struct {
    int opt; /* -1: unknown optional */
    const char *optstr;
    int sep;
    const char *explicit_arg;
} claw_ap_tuple;

#define CLAW_AP_MAX_TUPLES 16

/* str(int(text)) for base 10 (surrounding whitespace, sign, single '_'); saturates instead of
 * overflowing. */
CLAW_FN int claw_py_int(const char *text, long long *value)
{
    size_t a, z, n = strlen(text);
    claw_py_strip_span(text, n, &a, &z);
    const char *p = text + a, *e = text + z;
    bool neg = false, ok = p < e;
    if (ok && (*p == '+' || *p == '-'))
        neg = *p++ == '-';
    long long v = 0;
    bool digit = false;
    for (; ok && p < e; p++) {
        if (*p >= '0' && *p <= '9') {
            v = v < (LLONG_MAX - 9) / 10 ? v * 10 + (*p - '0') : LLONG_MAX / 2;
            digit = true;
        } else if (*p == '_' && digit && p + 1 < e && p[1] >= '0' && p[1] <= '9') {
            digit = false;
        } else {
            ok = false;
        }
    }
    if (!ok || !digit) {
        claw_buf b = {0};
        claw_buf_puts(&b, "invalid literal for int() with base 10: ");
        claw_repr(&b, text);
        claw_raise(CLAW_E_VALUE, "ValueError", "%s", b.data);
        claw_buf_free(&b);
        return -1;
    }
    *value = neg ? -v : v;
    return 0;
}

/* shutil.get_terminal_size().columns - 2: $COLUMNS, else the terminal of stdout, else 80. */
CLAW_FN long claw_ap_width(void)
{
    long long columns = 0;
    const char *env = getenv("COLUMNS");
    if (env && !claw_py_int(env, &columns))
        columns = columns > 1000000 ? 1000000 : columns < -1000000 ? -1000000 : columns;
    else
        columns = 0;
    if (columns <= 0) {
        struct winsize ws;
        columns = ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col ? ws.ws_col : 80;
    }
    return (long)columns - 2;
}

/* The metavar of an option's value or of the positional ("{a,b}" for choices). */
CLAW_FN char *claw_ap_pos_metavar(const claw_ap *ap)
{
    claw_buf b = {0};
    claw_buf_putc(&b, '{');
    for (size_t i = 0; ap->choices && ap->choices[i]; i++) {
        if (i)
            claw_buf_putc(&b, ',');
        claw_buf_puts(&b, ap->choices[i]);
    }
    claw_buf_putc(&b, '}');
    return claw_buf_take(&b);
}

typedef struct {
    char **items;
    size_t n;
} claw_ap_lines;

/* get_lines(parts, indent, prefix): wraps `parts` into lines of at most `width` columns, each
 * indented by `indent` spaces; with a prefix length the first line has no indent (it follows
 * the prefix). */
CLAW_FN void claw_ap_get_lines(claw_ap_lines *lines, char *const *parts, size_t count, size_t indent, long prefix_len,
                               long width)
{
    claw_buf line = {0};
    size_t in_line = 0, first = lines->n;
    long line_len = prefix_len >= 0 ? prefix_len - 1 : (long)indent - 1;
    for (size_t i = 0; i <= count; i++) {
        long part_len = i < count ? (long)strlen(parts[i]) : 0;
        if (i == count || (line_len + 1 + part_len > width && in_line)) {
            if (in_line) {
                lines->items = claw_xrealloc(lines->items, (lines->n + 1) * sizeof *lines->items);
                lines->items[lines->n++] = claw_sprintf("%*s%s", (int)indent, "", line.data);
                claw_buf_free(&line);
                in_line = 0;
                line_len = (long)indent - 1;
            }
            if (i == count)
                break;
        }
        if (in_line)
            claw_buf_putc(&line, ' ');
        claw_buf_puts(&line, parts[i]);
        in_line++;
        line_len += part_len + 1;
    }
    if (prefix_len >= 0 && lines->n > first)
        memmove(lines->items[first], lines->items[first] + indent, strlen(lines->items[first]) - indent + 1);
}

/* HelpFormatter._format_usage(): "usage: ..." wrapped at `width` columns. */
CLAW_FN void claw_ap_usage(const claw_ap *ap, long width, claw_buf *out)
{
    char *parts[CLAW_AP_MAX_TUPLES + 2];
    size_t nopt = 0, npos = 0;
    for (size_t i = 0; i < ap->nopts; i++) {
        const claw_ap_opt *o = &ap->opts[i];
        parts[nopt++] = o->kind == CLAW_AP_VALUE ? claw_sprintf("[%s %s]", o->strings[0], o->metavar)
                                                 : claw_sprintf("[%s]", o->strings[0]);
    }
    if (ap->pos_name)
        parts[nopt + npos++] = claw_ap_pos_metavar(ap);
    const char *prefix = "usage: ";
    size_t prefix_len = strlen(prefix), prog_len = strlen(ap->prog);
    size_t total = prefix_len + prog_len;
    for (size_t i = 0; i < nopt + npos; i++)
        total += 1 + strlen(parts[i]);
    claw_buf_puts(out, prefix);
    if ((long)total <= width) {
        claw_buf_puts(out, ap->prog);
        for (size_t i = 0; i < nopt + npos; i++) {
            claw_buf_putc(out, ' ');
            claw_buf_puts(out, parts[i]);
        }
    } else {
        claw_ap_lines lines = {0};
        char *prog = claw_strdup(ap->prog);
        char *with_prog[CLAW_AP_MAX_TUPLES + 3];
        with_prog[0] = prog;
        if ((double)(prefix_len + prog_len) <= 0.75 * (double)width) {
            size_t indent = prefix_len + prog_len + 1;
            if (nopt) {
                for (size_t i = 0; i < nopt; i++)
                    with_prog[1 + i] = parts[i];
                claw_ap_get_lines(&lines, with_prog, nopt + 1, indent, (long)prefix_len, width);
                claw_ap_get_lines(&lines, parts + nopt, npos, indent, -1, width);
            } else if (npos) {
                for (size_t i = 0; i < npos; i++)
                    with_prog[1 + i] = parts[nopt + i];
                claw_ap_get_lines(&lines, with_prog, npos + 1, indent, (long)prefix_len, width);
            } else {
                claw_ap_get_lines(&lines, with_prog, 1, indent, (long)prefix_len, width);
            }
        } else {
            size_t indent = prefix_len;
            claw_ap_lines all = {0};
            claw_ap_get_lines(&all, parts, nopt + npos, indent, -1, width);
            lines.items = claw_xmalloc(sizeof *lines.items);
            lines.items[lines.n++] = claw_strdup(ap->prog);
            if (all.n > 1) {
                for (size_t i = 0; i < all.n; i++)
                    free(all.items[i]);
                free(all.items);
                all = (claw_ap_lines){0};
                claw_ap_get_lines(&all, parts, nopt, indent, -1, width);
                claw_ap_get_lines(&all, parts + nopt, npos, indent, -1, width);
            }
            lines.items = claw_xrealloc(lines.items, (lines.n + all.n) * sizeof *lines.items);
            for (size_t i = 0; i < all.n; i++)
                lines.items[lines.n++] = all.items[i];
            free(all.items);
        }
        for (size_t i = 0; i < lines.n; i++) {
            if (i)
                claw_buf_putc(out, '\n');
            claw_buf_puts(out, lines.items[i]);
            free(lines.items[i]);
        }
        free(lines.items);
        free(prog);
    }
    claw_buf_putc(out, '\n');
    for (size_t i = 0; i < nopt + npos; i++)
        free(parts[i]);
}

/* One "  header  help" entry of the options listing (_format_action). */
CLAW_FN void claw_ap_entry(claw_buf *out, const char *header, const char *help, long help_position, long width)
{
    long help_width = width - help_position > 11 ? width - help_position : 11;
    long action_width = help_position - 4, indent_first = 0;
    long header_len = (long)strlen(header);
    claw_buf_puts(out, "  ");
    claw_buf_puts(out, header);
    if (!help) {
        claw_buf_putc(out, '\n');
        return;
    }
    if (header_len <= action_width) {
        for (long k = header_len; k < action_width + 2; k++)
            claw_buf_putc(out, ' ');
    } else {
        claw_buf_putc(out, '\n');
        indent_first = help_position;
    }
    /* textwrap.wrap(help, help_width) of a text made of single-spaced words */
    long line = -1;
    const char *p = help;
    while (*p) {
        const char *end = strchr(p, ' ');
        long len = end ? (long)(end - p) : (long)strlen(p);
        if (line >= 0 && line + 1 + len <= help_width) {
            claw_buf_putc(out, ' ');
            line += 1 + len;
        } else {
            if (line >= 0) {
                claw_buf_putc(out, '\n');
                indent_first = help_position;
            }
            for (long k = 0; k < indent_first; k++)
                claw_buf_putc(out, ' ');
            line = len;
        }
        claw_buf_add(out, p, (size_t)len);
        p += len + (end ? 1 : 0);
    }
    claw_buf_putc(out, '\n');
}

/* ArgumentParser.format_help() */
CLAW_FN void claw_ap_help(const claw_ap *ap, long width, claw_buf *out)
{
    claw_ap_usage(ap, width, out);
    char *pos = ap->pos_name ? claw_ap_pos_metavar(ap) : NULL;
    char **headers = claw_xmalloc((ap->nopts + 1) * sizeof *headers);
    size_t longest = pos ? strlen(pos) : 0;
    for (size_t i = 0; i < ap->nopts; i++) {
        const claw_ap_opt *o = &ap->opts[i];
        headers[i] = o->strings[1] ? claw_sprintf("%s, %s", o->strings[0], o->strings[1])
                                   : claw_strdup(o->strings[0]);
        if (o->kind == CLAW_AP_VALUE) {
            char *with_value = claw_sprintf("%s %s", headers[i], o->metavar);
            free(headers[i]);
            headers[i] = with_value;
        }
        if (strlen(headers[i]) > longest)
            longest = strlen(headers[i]);
    }
    long max_help_position = width - 20 > 4 ? width - 20 : 4;
    if (max_help_position > 24)
        max_help_position = 24;
    long help_position = (long)longest + 2 + 2 < max_help_position ? (long)longest + 2 + 2 : max_help_position;
    if (pos) {
        claw_buf_puts(out, "\npositional arguments:\n");
        claw_ap_entry(out, pos, NULL, help_position, width);
    }
    claw_buf_puts(out, "\noptions:\n");
    for (size_t i = 0; i < ap->nopts; i++)
        claw_ap_entry(out, headers[i], ap->opts[i].kind == CLAW_AP_HELP ? "show this help message and exit" : NULL,
                      help_position, width);
    for (size_t i = 0; i < ap->nopts; i++)
        free(headers[i]);
    free(headers);
    free(pos);
}

CLAW_FN _Noreturn void claw_ap_error(const claw_ap *ap, const char *msg)
{
    claw_buf b = {0};
    claw_ap_usage(ap, claw_ap_width(), &b);
    claw_buf_printf(&b, "%s: error: %s\n", ap->prog, msg);
    fwrite(b.data, 1, b.len, stderr);
    exit(2);
}

CLAW_FN char *claw_ap_action_name(const claw_ap *ap, int opt)
{
    if (opt < 0)
        return claw_strdup(ap->pos_name);
    const claw_ap_opt *o = &ap->opts[opt];
    if (o->strings[1])
        return claw_sprintf("%s/%s", o->strings[0], o->strings[1]);
    return claw_strdup(o->strings[0]);
}

CLAW_FN _Noreturn void claw_ap_arg_error(const claw_ap *ap, int opt, const char *msg)
{
    char *name = claw_ap_action_name(ap, opt);
    char *full = claw_sprintf("argument %s: %s", name, msg);
    claw_ap_error(ap, full);
}

/* ArgumentParser._parse_optional: 0 tuples means "positional". */
CLAW_FN size_t claw_ap_parse_optional(const claw_ap *ap, const char *arg, claw_ap_tuple *t)
{
    if (!arg[0] || arg[0] != '-')
        return 0;
    for (size_t i = 0; i < ap->nopts; i++)
        for (int j = 0; j < 2 && ap->opts[i].strings[j]; j++)
            if (!strcmp(arg, ap->opts[i].strings[j])) {
                t[0] = (claw_ap_tuple){(int)i, ap->opts[i].strings[j], CLAW_AP_SEP_NONE, NULL};
                return 1;
            }
    if (!arg[1])
        return 0;
    const char *eq = strchr(arg, '=');
    size_t pl = eq ? (size_t)(eq - arg) : strlen(arg);
    if (eq)
        for (size_t i = 0; i < ap->nopts; i++)
            for (int j = 0; j < 2 && ap->opts[i].strings[j]; j++) {
                const char *s = ap->opts[i].strings[j];
                if (strlen(s) == pl && !strncmp(s, arg, pl)) {
                    t[0] = (claw_ap_tuple){(int)i, s, CLAW_AP_SEP_EQ, eq + 1};
                    return 1;
                }
            }
    size_t n = 0;
    for (size_t i = 0; i < ap->nopts; i++)
        for (int j = 0; j < 2 && ap->opts[i].strings[j]; j++) {
            const char *s = ap->opts[i].strings[j];
            if (n >= CLAW_AP_MAX_TUPLES)
                break;
            if (arg[1] != '-' && strlen(s) == 2 && !strncmp(s, arg, 2))
                t[n++] = (claw_ap_tuple){(int)i, s, CLAW_AP_SEP_EMPTY, arg + 2};
            else if (!strncmp(s, arg, pl))
                t[n++] = (claw_ap_tuple){(int)i, s, eq ? CLAW_AP_SEP_EQ : CLAW_AP_SEP_NONE, eq ? eq + 1 : NULL};
        }
    if (n)
        return n;
    if ((arg[1] >= '0' && arg[1] <= '9') || (arg[1] == '.' && arg[2] >= '0' && arg[2] <= '9'))
        return 0;
    if (strchr(arg, ' '))
        return 0;
    t[0] = (claw_ap_tuple){-1, arg, CLAW_AP_SEP_NONE, NULL};
    return 1;
}

typedef struct {
    claw_ap *ap;
    char **args;
    size_t n;
    char *pattern;
    claw_ap_tuple (*tuples)[CLAW_AP_MAX_TUPLES];
    size_t *ntuples;
    const char **extras;
    size_t nextras;
    bool pos_done;
} claw_ap_state;

CLAW_FN void claw_ap_take(claw_ap_state *st, int opt, const char *value)
{
    claw_ap_opt *o = &st->ap->opts[opt];
    if (o->kind == CLAW_AP_HELP) {
        claw_buf b = {0};
        claw_ap_help(st->ap, claw_ap_width(), &b);
        fwrite(b.data, 1, b.len, stdout);
        exit(claw_exit_status(0)); /* the interpreter's final flush may still fail */
    }
    if (o->kind == CLAW_AP_FLAG)
        o->flag = true;
    else
        o->value = value;
}

CLAW_FN size_t claw_ap_consume_positionals(claw_ap_state *st, size_t start)
{
    if (!st->ap->pos_name || st->pos_done)
        return start;
    size_t k = start;
    while (st->pattern[k] == '-')
        k++;
    if (st->pattern[k] != 'A')
        return start;
    k++;
    while (st->pattern[k] == '-')
        k++;
    bool has_dash = memchr(st->pattern + start, '-', k - start) != NULL, removed = false;
    const char *value = NULL;
    for (size_t i = start; i < k; i++) {
        if (has_dash && !removed && !strcmp(st->args[i], "--")) {
            removed = true;
            continue;
        }
        value = st->args[i];
    }
    bool ok = false;
    for (size_t i = 0; st->ap->choices[i]; i++)
        ok |= !strcmp(st->ap->choices[i], value);
    if (!ok) {
        claw_buf b = {0};
        claw_buf_puts(&b, "invalid choice: ");
        claw_repr(&b, value);
        claw_buf_puts(&b, " (choose from ");
        for (size_t i = 0; st->ap->choices[i]; i++) {
            if (i)
                claw_buf_puts(&b, ", ");
            claw_repr(&b, st->ap->choices[i]);
        }
        claw_buf_putc(&b, ')');
        claw_ap_arg_error(st->ap, -1, b.data);
    }
    st->ap->pos_value = value;
    st->pos_done = true;
    return k;
}

CLAW_FN size_t claw_ap_consume_optional(claw_ap_state *st, size_t start)
{
    claw_ap *ap = st->ap;
    if (st->ntuples[start] > 1) {
        claw_buf b = {0};
        claw_buf_printf(&b, "ambiguous option: %s could match ", st->args[start]);
        for (size_t i = 0; i < st->ntuples[start]; i++)
            claw_buf_printf(&b, "%s%s", i ? ", " : "", st->tuples[start][i].optstr);
        claw_ap_error(ap, b.data);
    }
    claw_ap_tuple t = st->tuples[start][0];
    int actions[CLAW_AP_MAX_TUPLES];
    const char *values[CLAW_AP_MAX_TUPLES];
    size_t nact = 0, stop = start + 1;
    char *extra = NULL;
    for (;;) {
        if (t.opt < 0) {
            st->extras[st->nextras++] = st->args[start];
            return start + 1;
        }
        int kind = ap->opts[t.opt].kind;
        if (t.explicit_arg) {
            int arg_count = kind == CLAW_AP_VALUE ? 1 : 0;
            if (arg_count == 0 && t.optstr[1] != '-' && t.explicit_arg[0]) {
                if (t.sep == CLAW_AP_SEP_EQ || t.explicit_arg[0] == '-') {
                    char *r = claw_repr_str(t.explicit_arg);
                    char *m = claw_sprintf("ignored explicit argument %s", r);
                    claw_ap_arg_error(ap, t.opt, m);
                }
                if (nact < CLAW_AP_MAX_TUPLES) {
                    actions[nact] = t.opt;
                    values[nact++] = NULL;
                }
                char next[3] = {'-', t.explicit_arg[0], '\0'};
                int found = -1;
                const char *found_str = NULL;
                for (size_t i = 0; i < ap->nopts && found < 0; i++)
                    for (int j = 0; j < 2 && ap->opts[i].strings[j]; j++)
                        if (!strcmp(ap->opts[i].strings[j], next)) {
                            found = (int)i;
                            found_str = ap->opts[i].strings[j];
                            break;
                        }
                if (found >= 0) {
                    const char *e = t.explicit_arg + 1;
                    t.opt = found;
                    t.optstr = found_str;
                    if (!*e) {
                        t.sep = CLAW_AP_SEP_NONE;
                        t.explicit_arg = NULL;
                    } else if (*e == '=') {
                        t.sep = CLAW_AP_SEP_EQ;
                        t.explicit_arg = e + 1;
                    } else {
                        t.sep = CLAW_AP_SEP_EMPTY;
                        t.explicit_arg = e;
                    }
                    continue;
                }
                extra = claw_sprintf("-%s", t.explicit_arg);
                st->extras[st->nextras++] = extra;
                stop = start + 1;
                break;
            } else if (arg_count == 1) {
                actions[nact] = t.opt;
                values[nact++] = t.explicit_arg;
                stop = start + 1;
                break;
            } else {
                char *r = claw_repr_str(t.explicit_arg);
                char *m = claw_sprintf("ignored explicit argument %s", r);
                claw_ap_arg_error(ap, t.opt, m);
            }
        } else {
            if (kind == CLAW_AP_VALUE) {
                if (st->pattern[start + 1] != 'A')
                    claw_ap_arg_error(ap, t.opt, "expected one argument");
                actions[nact] = t.opt;
                values[nact++] = st->args[start + 1];
                stop = start + 2;
            } else {
                actions[nact] = t.opt;
                values[nact++] = NULL;
                stop = start + 1;
            }
            break;
        }
    }
    for (size_t i = 0; i < nact; i++)
        claw_ap_take(st, actions[i], values[i]);
    return stop;
}

/* ArgumentParser.parse_args(): exits with status 2 (errors) or 0 (help). */
CLAW_FN void claw_ap_parse(claw_ap *ap, int argc, char **argv)
{
    claw_ap_state st = {0};
    st.ap = ap;
    st.args = argv + 1;
    st.n = argc > 1 ? (size_t)argc - 1 : 0;
    st.pattern = claw_xmalloc(st.n + 2);
    st.tuples = claw_xmalloc((st.n + 1) * sizeof *st.tuples);
    st.ntuples = calloc(st.n + 1, sizeof *st.ntuples);
    st.extras = claw_xmalloc((st.n + 1) * sizeof *st.extras);
    if (!st.ntuples)
        claw_oom();
    bool rest = false;
    for (size_t i = 0; i < st.n; i++) {
        if (rest) {
            st.pattern[i] = 'A';
        } else if (!strcmp(st.args[i], "--")) {
            st.pattern[i] = '-';
            rest = true;
        } else {
            st.ntuples[i] = claw_ap_parse_optional(ap, st.args[i], st.tuples[i]);
            st.pattern[i] = st.ntuples[i] ? 'O' : 'A';
        }
    }
    st.pattern[st.n] = st.pattern[st.n + 1] = '\0';
    ssize_t max_opt = -1;
    for (size_t i = 0; i < st.n; i++)
        if (st.pattern[i] == 'O')
            max_opt = (ssize_t)i;
    size_t start = 0;
    while ((ssize_t)start <= max_opt) {
        size_t next = start;
        while ((ssize_t)next <= max_opt && st.pattern[next] != 'O')
            next++;
        if (start != next) {
            size_t end = claw_ap_consume_positionals(&st, start);
            if (end > start) {
                start = end;
                continue;
            }
            start = end;
        }
        if (st.pattern[start] != 'O') {
            for (size_t i = start; i < next; i++)
                st.extras[st.nextras++] = st.args[i];
            start = next;
        }
        start = claw_ap_consume_optional(&st, start);
    }
    size_t stop = claw_ap_consume_positionals(&st, start);
    for (size_t i = stop; i < st.n; i++)
        st.extras[st.nextras++] = st.args[i];
    if (ap->pos_name && !st.pos_done) {
        char *m = claw_sprintf("the following arguments are required: %s", ap->pos_name);
        claw_ap_error(ap, m);
    }
    if (st.nextras) {
        claw_buf b = {0};
        claw_buf_puts(&b, "unrecognized arguments:");
        for (size_t i = 0; i < st.nextras; i++)
            claw_buf_printf(&b, " %s", st.extras[i]);
        claw_ap_error(ap, b.data);
    }
}

CLAW_FN const char *claw_prog_name(const char *argv0)
{
    const char *slash = argv0 ? strrchr(argv0, '/') : NULL;
    return slash ? slash + 1 : (argv0 ? argv0 : "");
}

/* ======================================================================== */
/* Eden controller configuration                                            */
/* ======================================================================== */

typedef struct {
    char *key, *value;
} eden_kv;

typedef struct {
    char *name, *guid;
    eden_kv *map;
    size_t nmap;
    unsigned vendor, product;
    int port;
} eden_pad;

typedef struct {
    eden_pad *items;
    size_t n;
} eden_pads;

#define EDEN_CLAW_VENDOR 0x0DB0
#define EDEN_CLAW_PRODUCT 0x1901

/* pad.mapping.get(key): the last duplicate wins like dict(). */
CLAW_FN const char *eden_map_get(const eden_pad *pad, const char *key)
{
    for (size_t i = pad->nmap; i-- > 0;)
        if (!strcmp(pad->map[i].key, key))
            return pad->map[i].value;
    return NULL;
}

/* Parses an SDL mapping string "guid,name,key:value,..." */
CLAW_FN void eden_parse_mapping(eden_pad *pad, const char *raw)
{
    const char *comma = strchr(raw, ',');
    pad->guid = comma ? claw_strndup(raw, (size_t)(comma - raw)) : claw_strdup(raw);
    if (!comma)
        return;
    const char *second = strchr(comma + 1, ',');
    if (!second)
        return;
    const char *p = second + 1;
    for (;;) {
        const char *end = strchr(p, ',');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        const char *colon = memchr(p, ':', len);
        if (colon) {
            pad->map = claw_xrealloc(pad->map, (pad->nmap + 1) * sizeof *pad->map);
            pad->map[pad->nmap].key = claw_strndup(p, (size_t)(colon - p));
            pad->map[pad->nmap].value = claw_strndup(colon + 1, len - (size_t)(colon - p) - 1);
            pad->nmap++;
        }
        if (!end)
            break;
        p = end + 1;
    }
}

typedef int (*eden_sdl_init_fn)(uint32_t);
typedef int (*eden_sdl_count_fn)(void);
typedef int (*eden_sdl_index_fn)(int);
typedef const char *(*eden_sdl_name_fn)(int);
typedef unsigned short (*eden_sdl_u16_fn)(int);
typedef char *(*eden_sdl_mapping_fn)(int);
typedef void (*eden_sdl_free_fn)(void *);
typedef void (*eden_sdl_quit_fn)(void);

CLAW_FN int eden_sym(void *lib, const char *name, void *fn_out)
{
    dlerror();
    void *sym = dlsym(lib, name);
    const char *err = dlerror();
    if (err)
        return claw_raise(CLAW_E_OTHER, "AttributeError", "%s", err);
    memcpy(fn_out, &sym, sizeof sym);
    return 0;
}

CLAW_FN void eden_pads_free(eden_pads *pads)
{
    for (size_t i = 0; i < pads->n; i++) {
        eden_pad *p = &pads->items[i];
        free(p->name);
        free(p->guid);
        for (size_t k = 0; k < p->nmap; k++) {
            free(p->map[k].key);
            free(p->map[k].value);
        }
        free(p->map);
    }
    free(pads->items);
    pads->items = NULL;
    pads->n = 0;
}

/* discover_pads(): connected SDL game controllers in SDL's order. */
CLAW_FN int eden_discover_pads(eden_pads *out)
{
    out->items = NULL;
    out->n = 0;
    setenv("SDL_GAMECONTROLLER_USE_BUTTON_LABELS", "1", 1);
    void *lib = dlopen("libSDL2-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        return claw_raise(CLAW_E_OS, "OSError", "%s", dlerror());
    eden_sdl_init_fn sdl_init;
    eden_sdl_count_fn num_joysticks;
    eden_sdl_index_fn is_controller;
    eden_sdl_name_fn name_for_index;
    eden_sdl_u16_fn get_vendor, get_product;
    eden_sdl_mapping_fn mapping_for_index;
    eden_sdl_free_fn sdl_free;
    eden_sdl_quit_fn sdl_quit;
    if (eden_sym(lib, "SDL_Init", &sdl_init) || eden_sym(lib, "SDL_NumJoysticks", &num_joysticks) ||
        eden_sym(lib, "SDL_IsGameController", &is_controller) ||
        eden_sym(lib, "SDL_JoystickNameForIndex", &name_for_index) ||
        eden_sym(lib, "SDL_JoystickGetDeviceVendor", &get_vendor) ||
        eden_sym(lib, "SDL_JoystickGetDeviceProduct", &get_product) ||
        eden_sym(lib, "SDL_GameControllerMappingForDeviceIndex", &mapping_for_index) ||
        eden_sym(lib, "SDL_free", &sdl_free))
        return -1;
    if (sdl_init(0x2000) != 0)
        return claw_raise(CLAW_E_RUNTIME, "RuntimeError", "SDL gamepad initialization failed");
    int count = num_joysticks();
    for (int index = 0; index < count; index++) {
        if (!is_controller(index))
            continue;
        char *pointer = mapping_for_index(index);
        if (!pointer)
            continue;
        size_t rawlen = strlen(pointer);
        if (claw_utf8_check(pointer, rawlen)) {
            sdl_free(pointer);
            eden_pads_free(out);
            return -1;
        }
        char *raw = claw_strndup(pointer, rawlen);
        sdl_free(pointer);
        eden_pad pad = {0};
        const char *name = name_for_index(index);
        if (!name) {
            free(raw);
            eden_pads_free(out);
            return claw_raise(CLAW_E_OTHER, "AttributeError", "'NoneType' object has no attribute 'decode'");
        }
        if (claw_utf8_check(name, strlen(name))) {
            free(raw);
            eden_pads_free(out);
            return -1;
        }
        pad.name = claw_strdup(name);
        eden_parse_mapping(&pad, raw);
        free(raw);
        pad.vendor = get_vendor(index);
        pad.product = get_product(index);
        out->items = claw_xrealloc(out->items, (out->n + 1) * sizeof *out->items);
        out->items[out->n++] = pad;
    }
    if (eden_sym(lib, "SDL_Quit", &sdl_quit)) {
        eden_pads_free(out);
        return -1;
    }
    sdl_quit();
    return 0;
}

CLAW_FN bool eden_is_claw(const eden_pad *pad)
{
    return pad->vendor == EDEN_CLAW_VENDOR && pad->product == EDEN_CLAW_PRODUCT;
}

/* prepare_pads(): per-GUID ports, integrated controller first (stable).
 * The returned array shares the strings of the input. */
CLAW_FN eden_pad *eden_prepare_pads(const eden_pads *pads)
{
    eden_pad *numbered = claw_xmalloc((pads->n + 1) * sizeof *numbered);
    for (size_t i = 0; i < pads->n; i++) {
        numbered[i] = pads->items[i];
        numbered[i].port = 0;
        for (size_t k = 0; k < i; k++)
            if (!strcmp(pads->items[k].guid, pads->items[i].guid))
                numbered[i].port++;
    }
    eden_pad *sorted = claw_xmalloc((pads->n + 1) * sizeof *sorted);
    size_t o = 0;
    for (size_t i = 0; i < pads->n; i++)
        if (eden_is_claw(&numbered[i]))
            sorted[o++] = numbered[i];
    for (size_t i = 0; i < pads->n; i++)
        if (!eden_is_claw(&numbered[i]))
            sorted[o++] = numbered[i];
    free(numbered);
    return sorted;
}

/* legacy_guid(): Eden 0.2.1's SDL uses the pre-CRC Linux joystick GUID. */
CLAW_FN char *eden_legacy_guid(const char *guid)
{
    size_t n = strlen(guid);
    bool ok = n == 32;
    for (size_t i = 0; ok && i < n; i++) {
        char c = guid[i];
        ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }
    if (!ok) {
        claw_raise(CLAW_E_VALUE, "ValueError", "Invalid SDL GUID: %s", guid);
        return NULL;
    }
    char *out = claw_strdup(guid);
    for (size_t i = 0; i < 32; i++) {
        if (i >= 4 && i < 8)
            out[i] = '0';
        else if (out[i] >= 'A' && out[i] <= 'F')
            out[i] = (char)(out[i] - 'A' + 'a');
    }
    return out;
}

CLAW_FN bool eden_digits(const char *s, size_t n)
{
    if (!n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

/* re.fullmatch(r"a(\d+)(~?)", raw) */
CLAW_FN bool eden_axis_match(const char *raw, size_t *digits_len, bool *tilde)
{
    if (!raw || raw[0] != 'a')
        return false;
    size_t n = strlen(raw + 1);
    *tilde = n && raw[n] == '~';
    *digits_len = n - (*tilde ? 1 : 0);
    return eden_digits(raw + 1, *digits_len);
}

/* binding(): Eden's engine string for one SDL mapping entry, or NULL. */
CLAW_FN char *eden_binding(const eden_pad *pad, const char *legacy, const char *mapping_key)
{
    const char *raw = eden_map_get(pad, mapping_key);
    if (!raw)
        raw = "";
    size_t n = strlen(raw);
    char *prefix = claw_sprintf("engine:sdl,port:%d,guid:%s,", pad->port, legacy);
    char *result = NULL;
    if (n >= 2 && raw[0] == 'b' && eden_digits(raw + 1, n - 1)) {
        result = claw_sprintf("%sbutton:%s", prefix, raw + 1);
    } else if (n >= 4 && raw[0] == 'h') {
        const char *dot = strchr(raw, '.');
        if (dot && eden_digits(raw + 1, (size_t)(dot - raw - 1)) && strlen(dot) == 2 &&
            strchr("1248", dot[1])) {
            const char *dir = dot[1] == '1' ? "up" : dot[1] == '2' ? "right" : dot[1] == '4' ? "down" : "left";
            result = claw_sprintf("%shat:%.*s,direction:%s", prefix, (int)(dot - raw - 1), raw + 1, dir);
        }
    }
    if (!result) {
        const char *p = raw;
        char sign = 0;
        if (*p == '+' || *p == '-')
            sign = *p++;
        size_t dl;
        bool tilde;
        if (eden_axis_match(p, &dl, &tilde)) {
            char invert = (sign == '-' || tilde) ? '-' : '+';
            result = claw_sprintf("%saxis:%.*s,threshold:0.500000,invert:%c", prefix, (int)dl, p + 1, invert);
        }
    }
    free(prefix);
    return result;
}

CLAW_FN char *eden_analog_binding(const eden_pad *pad, const char *legacy, const char *side)
{
    char *kx = claw_sprintf("%sx", side), *ky = claw_sprintf("%sy", side);
    const char *rx = eden_map_get(pad, kx), *ry = eden_map_get(pad, ky);
    free(kx);
    free(ky);
    size_t xl, yl;
    bool xt, yt;
    if (!eden_axis_match(rx ? rx : "", &xl, &xt) || !eden_axis_match(ry ? ry : "", &yl, &yt))
        return NULL;
    return claw_sprintf("engine:sdl,port:%d,guid:%s,axis_x:%.*s,axis_y:%.*s,offset_x:0.000000,"
                        "offset_y:0.000000,invert_x:%c,invert_y:%c,deadzone:0.150000",
                        pad->port, legacy, (int)xl, rx + 1, (int)yl, ry + 1, xt ? '-' : '+', yt ? '-' : '+');
}

typedef struct {
    eden_kv *items;
    size_t n;
} eden_changes;

CLAW_FN void eden_changes_set(eden_changes *c, char *key, char *value)
{
    for (size_t i = 0; i < c->n; i++)
        if (!strcmp(c->items[i].key, key)) {
            free(c->items[i].value);
            free(key);
            c->items[i].value = value;
            return;
        }
    c->items = claw_xrealloc(c->items, (c->n + 1) * sizeof *c->items);
    c->items[c->n++] = (eden_kv){key, value};
}

CLAW_FN const char *eden_changes_get(const eden_changes *c, const char *key, size_t keylen)
{
    for (size_t i = 0; i < c->n; i++)
        if (strlen(c->items[i].key) == keylen && !memcmp(c->items[i].key, key, keylen))
            return c->items[i].value;
    return NULL;
}

static const char *const eden_button_keys[][2] = {
    {"a", "a"},           {"b", "b"},
    {"x", "x"},           {"y", "y"},
    {"lstick", "leftstick"},   {"rstick", "rightstick"},
    {"l", "leftshoulder"},     {"r", "rightshoulder"},
    {"zl", "lefttrigger"},     {"zr", "righttrigger"},
    {"plus", "start"},         {"minus", "back"},
    {"dleft", "dpleft"},       {"dup", "dpup"},
    {"dright", "dpright"},     {"ddown", "dpdown"},
    {"slleft", "leftshoulder"},  {"srleft", "rightshoulder"},
    {"slright", "leftshoulder"}, {"srright", "rightshoulder"},
    {"home", "guide"},         {"screenshot", "misc1"},
};

/* render_config(): rewrite the controller keys of qt-config.ini text. */
CLAW_FN int eden_render_config(const char *source, size_t srclen, const eden_pads *pads, char **out, size_t *outlen)
{
    eden_pad *prepared = eden_prepare_pads(pads);
    eden_pad *usable[4];
    size_t nusable = 0;
    for (size_t i = 0; i < pads->n && nusable < 4; i++) {
        eden_pad *p = &prepared[i];
        if (eden_map_get(p, "a") && eden_map_get(p, "b") && eden_map_get(p, "leftx") && eden_map_get(p, "lefty"))
            usable[nusable++] = p;
    }
    eden_changes changes = {0};
    for (size_t i = 0; i < 4; i++)
        eden_changes_set(&changes, claw_sprintf("player_%zu_connected", i), claw_strdup(i < nusable ? "true" : "false"));
    for (size_t i = 0; i < nusable; i++) {
        eden_pad *pad = usable[i];
        char *legacy = eden_legacy_guid(pad->guid);
        if (!legacy) {
            free(prepared);
            return -1;
        }
        eden_changes_set(&changes, claw_sprintf("player_%zu_type", i), claw_strdup("0"));
        for (size_t k = 0; k < sizeof eden_button_keys / sizeof eden_button_keys[0]; k++) {
            char *value = eden_binding(pad, legacy, eden_button_keys[k][1]);
            if (value) {
                eden_changes_set(&changes, claw_sprintf("player_%zu_button_%s", i, eden_button_keys[k][0]),
                                 claw_sprintf("\"%s\"", value));
                free(value);
            }
        }
        for (int s = 0; s < 2; s++) {
            char *value = eden_analog_binding(pad, legacy, s == 0 ? "left" : "right");
            if (value) {
                eden_changes_set(&changes, claw_sprintf("player_%zu_%cstick", i, s == 0 ? 'l' : 'r'),
                                 claw_sprintf("\"%s\"", value));
                free(value);
            }
        }
        free(legacy);
    }
    eden_changes_set(&changes, claw_strdup("fullscreen"), claw_strdup("true"));
    eden_changes_set(&changes, claw_strdup("disableControllerApplet"), claw_strdup("true"));

    claw_buf result = {0};
    size_t i = 0;
    while (i < srclen) {
        /* str.splitlines(keepends=True) */
        size_t start = i, end = i;
        while (end < srclen) {
            uint32_t cp;
            size_t l = claw_utf8_cp(source + end, srclen - end, &cp);
            end += l;
            if (claw_py_linebreak(cp)) {
                if (cp == '\r' && end < srclen && source[end] == '\n')
                    end++;
                break;
            }
        }
        i = end;
        const char *line = source + start;
        size_t len = end - start;
        const char *eq = memchr(line, '=', len);
        size_t keylen = eq ? (size_t)(eq - line) : len;
        bool newline = len && line[len - 1] == '\n';
        static const char suffix[] = "\\default";
        size_t sl = sizeof suffix - 1;
        bool replaced = false;
        const char *value = eden_changes_get(&changes, line, keylen);
        if (!value && keylen >= sl && !memcmp(line + keylen - sl, suffix, sl) &&
            eden_changes_get(&changes, line, keylen - sl)) {
            claw_buf_add(&result, line, keylen);
            claw_buf_puts(&result, "=false");
            if (newline)
                claw_buf_putc(&result, '\n');
            replaced = true;
        } else if (value) {
            claw_buf_add(&result, line, keylen);
            claw_buf_putc(&result, '=');
            claw_buf_puts(&result, value);
            if (newline)
                claw_buf_putc(&result, '\n');
            replaced = true;
        }
        if (!replaced)
            claw_buf_add(&result, line, len);
    }
    for (size_t k = 0; k < changes.n; k++) {
        free(changes.items[k].key);
        free(changes.items[k].value);
    }
    free(changes.items);
    free(prepared);
    *outlen = result.len;
    *out = claw_buf_take(&result);
    return 0;
}

/* The JSON summary printed before any change. */
CLAW_FN int eden_pads_json(const eden_pads *pads, claw_buf *b)
{
    eden_pad *prepared = eden_prepare_pads(pads);
    char **legacy = claw_xmalloc((pads->n + 1) * sizeof *legacy);
    for (size_t i = 0; i < pads->n; i++) {
        legacy[i] = eden_legacy_guid(prepared[i].guid);
        if (!legacy[i]) {
            for (size_t k = 0; k < i; k++)
                free(legacy[k]);
            free(legacy);
            free(prepared);
            return -1;
        }
    }
    if (!pads->n) {
        claw_buf_puts(b, "[]");
    } else {
        claw_buf_puts(b, "[\n");
        for (size_t i = 0; i < pads->n; i++) {
            claw_buf_puts(b, "  {\n    \"name\": ");
            claw_json_string(b, prepared[i].name, strlen(prepared[i].name));
            claw_buf_puts(b, ",\n    \"guid\": ");
            claw_json_string(b, legacy[i], strlen(legacy[i]));
            claw_buf_printf(b, ",\n    \"port\": %d,\n    \"vendor\": \"%04x\",\n    \"product\": \"%04x\"\n  }%s\n",
                            prepared[i].port, prepared[i].vendor, prepared[i].product,
                            i + 1 < pads->n ? "," : "");
        }
        claw_buf_puts(b, "]");
    }
    for (size_t i = 0; i < pads->n; i++)
        free(legacy[i]);
    free(legacy);
    free(prepared);
    return 0;
}

CLAW_FN int eden_apply(const char *config, const eden_pads *pads)
{
    char *current;
    size_t curlen;
    if (claw_read_text(config, &current, &curlen))
        return -1;
    char *proposed;
    size_t proplen;
    if (eden_render_config(current, curlen, pads, &proposed, &proplen)) {
        free(current);
        return -1;
    }
    int rc = -1;
    char *backup = NULL, *parent = NULL, *tmp = NULL;
    if (proplen == curlen && !memcmp(proposed, current, curlen)) {
        rc = 0;
        goto out;
    }
    char *suffix = claw_sprintf("%s.before-controller-autoconfig", claw_path_suffix(config));
    backup = claw_path_with_suffix(config, suffix);
    free(suffix);
    if (!backup)
        goto out;
    if (!claw_exists(backup) && claw_copy2(config, backup))
        goto out;
    parent = claw_path_parent(config);
    if (claw_write_named_temp(parent, proposed, proplen, &tmp))
        goto out;
    struct stat st;
    if (stat(config, &st)) {
        claw_raise_errno(errno, config);
        unlink(tmp);
        goto out;
    }
    if (chmod(tmp, st.st_mode & 07777)) {
        claw_raise_errno(errno, tmp);
        unlink(tmp);
        goto out;
    }
    if (claw_replace(tmp, config)) {
        unlink(tmp);
        goto out;
    }
    rc = 0;
out:
    free(current);
    free(proposed);
    free(backup);
    free(parent);
    free(tmp);
    return rc;
}

#ifndef CLAW_EDEN_NO_MAIN
static int eden_main(const char *config, bool dry_run)
{
    eden_pads pads;
    if (eden_discover_pads(&pads))
        return -1;
    claw_buf json = {0};
    if (eden_pads_json(&pads, &json)) {
        eden_pads_free(&pads);
        return -1;
    }
    claw_buf_putc(&json, '\n');
    int rc = claw_print(json.data, json.len, false);
    claw_buf_free(&json);
    if (!rc && !dry_run)
        rc = eden_apply(config, &pads);
    eden_pads_free(&pads);
    return rc;
}

int main(int argc, char **argv)
{
    claw_runtime_init();
    char *default_config = claw_home_path(".config/eden/qt-config.ini");
    claw_ap_opt opts[] = {
        {{"-h", "--help"}, CLAW_AP_HELP, false, NULL, NULL},
        {{"--config", NULL}, CLAW_AP_VALUE, false, default_config, "CONFIG"},
        {{"--dry-run", NULL}, CLAW_AP_FLAG, false, NULL, NULL},
    };
    claw_ap ap = {
        .prog = claw_prog_name(argv[0]),
        .opts = opts,
        .nopts = 3,
    };
    claw_ap_parse(&ap, argc, argv);
    char *config = claw_path_norm(opts[1].value);
    int rc = eden_main(config, opts[2].flag) ? claw_report_error() : 0;
    free(config);
    free(default_config);
    return claw_exit_status(rc);
}
#endif

#endif /* CLAW_EDEN_CONTROLLERS_C */
