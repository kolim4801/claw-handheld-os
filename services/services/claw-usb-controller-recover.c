/*
 * claw-usb-controller-recover - recover a wired Nintendo Pro Controller whose
 * first HID probe timed out.  C rewrite of claw-usb-controller-recover.py.
 *
 * Only the USB port holding a 057e:2009 controller is cycled, and only when
 * hid_nintendo has remained unbound.  Identical state machine:
 *  - candidates: /sys/bus/usb/devices/[0-9]*-[0-9]* (directory order) with
 *    idVendor 057e, idProduct 2009 (stripped, lower-cased), a resolvable
 *    "port" link and a regular <port>/disable file; key = resolved port path;
 *  - bound = some <dev>:*\/0003:057E:2009.*\/driver symlink resolving to a
 *    directory named "nintendo" -> forget the port's state;
 *  - unbound: state {since=now, last=0, tries=0}; after 8 s unbound, at most
 *    2 attempts 20 s apart: print the "Recovering ..." line, write "1" to
 *    disable, sleep 2 s, write "0" (always, like the Python finally:);
 *  - ports no longer present are forgotten;
 *  - wait: 2 s sleep + drain while a controller can still be retried,
 *    otherwise block until a uevent with SUBSYSTEM=usb or SUBSYSTEM=hid.
 *
 * Differences from the Python original:
 *  - a netlink overflow (ENOBUFS) counts as a usb/hid event and a broken
 *    socket falls back to 2 s polling (the Python would crash and lose its
 *    retry counters on the runit restart);
 *  - at most 16 ports are tracked at once (a 17th unbound controller is
 *    ignored until a slot frees up).
 *
 * Overrides: CLAW_SYSFS_ROOT (default /sys), CLAW_DRY_RUN=1 (print the
 * port writes instead of performing them; the 2 s pause is kept).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/netlink.h>

#define UR_VENDOR "057e"
#define UR_PRODUCT "2009"
#define UR_HID_PREFIX "0003:057E:2009."
#define UR_POLL_NS 2000000000LL
#define UR_UNBOUND_NS 8000000000LL
#define UR_RETRY_NS 20000000000LL
#define UR_MAX_RETRIES 2
#define UR_CYCLE_MS 2000
#define UR_MAX_PORTS 16
#define UR_KEY_MAX 512

/* ---- time ------------------------------------------------------------- */

static int64_t ur_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void ur_sleep_ns(int64_t ns)
{
    if (ns <= 0)
        return;
    int64_t t = ur_now_ns() + ns;
    struct timespec ts = { .tv_sec = (time_t)(t / 1000000000LL),
                           .tv_nsec = (long)(t % 1000000000LL) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

/* ---- messages ------------------------------------------------------------ */

typedef struct { char *s; size_t n, cap; } ur_str;

static void ur_add(ur_str *b, const char *s, size_t l)
{
    if (b->cap == 0 || b->n + 1 >= b->cap)
        return;
    if (l > b->cap - 1 - b->n)
        l = b->cap - 1 - b->n;
    memcpy(b->s + b->n, s, l);
    b->n += l;
    b->s[b->n] = '\0';
}

/* str(OSError): "[Errno N] text" plus ": 'path'" when the open failed. */
static void ur_oserror(ur_str *b, int e, const char *path)
{
    char t[128];
    int m = snprintf(t, sizeof t, "[Errno %d] %s", e, strerror(e));
    if (m > 0)
        ur_add(b, t, (size_t)m < sizeof t ? (size_t)m : sizeof t - 1);
    if (!path)
        return;
    char q = (strchr(path, '\'') && !strchr(path, '"')) ? '"' : '\'';
    ur_add(b, ": ", 2);
    ur_add(b, &q, 1);
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == q)
            ur_add(b, "\\", 1);
        ur_add(b, p, 1);
    }
    ur_add(b, &q, 1);
}

/* ---- state machine ---------------------------------------------------------- */

typedef struct {
    char key[UR_KEY_MAX];       /* resolved port path */
    int64_t since, last;
    int tries;
    unsigned char used, seen;
} ur_state;

struct ur_ctx;
typedef int (*ur_cycle_fn)(struct ur_ctx *c, const char *port, char *err, size_t size);

typedef struct ur_ctx {
    char devices[PATH_MAX];     /* <sysfs>/bus/usb/devices */
    ur_state st[UR_MAX_PORTS];
    ur_cycle_fn cycle;
    FILE *out;
    int dry_run;
    int cycle_ms;
    void *test;
} ur_ctx;

/* Directory listing of <sysfs>/bus/usb/devices, refilled every pass. */
static char ur_list[65536] __attribute__((aligned(8)));
static size_t ur_list_len;

static int ur_list_read(int dfd)
{
    ur_list_len = 0;
    for (;;) {
        ssize_t n = getdents64(dfd, ur_list + ur_list_len, sizeof ur_list - ur_list_len);
        if (n <= 0)
            return n < 0 ? -1 : 0;
        ur_list_len += (size_t)n;
        if (sizeof ur_list - ur_list_len < 1024)
            return 0; /* thousands of USB entries: keep what fits */
    }
}

static const char *ur_list_next(size_t *off)
{
    while (*off < ur_list_len) {
        struct dirent64 *d = (struct dirent64 *)(void *)(ur_list + *off);
        *off += d->d_reclen;
        if (strcmp(d->d_name, ".") != 0 && strcmp(d->d_name, "..") != 0)
            return d->d_name;
    }
    return NULL;
}

/* read_text().strip().lower() of a small attribute; -1 on any error. */
static int ur_read_attr(int dfd, const char *rel, char *buf, size_t size)
{
    int fd = openat(dfd, rel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n;
    do n = read(fd, buf, size - 1); while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 0)
        return -1;
    size_t a = 0, b = (size_t)n;
    while (a < b && (buf[a] == ' ' || (buf[a] >= '\t' && buf[a] <= '\r') || (buf[a] >= 0x1c && buf[a] <= 0x1f))) a++;
    while (b > a && (buf[b - 1] == ' ' || (buf[b - 1] >= '\t' && buf[b - 1] <= '\r') || (buf[b - 1] >= 0x1c && buf[b - 1] <= 0x1f))) b--;
    memmove(buf, buf + a, b - a);
    buf[b - a] = '\0';
    for (char *p = buf; *p; p++)
        if (*p >= 'A' && *p <= 'Z')
            *p = (char)(*p - 'A' + 'a');
    return (int)(b - a);
}

static const char *ur_basename(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* native_driver_bound(): some <name>:*\/0003:057E:2009.*\/driver -> .../nintendo */
static int ur_native_bound(const ur_ctx *c, const char *name)
{
    static char hid[8192] __attribute__((aligned(8)));
    size_t nlen = strlen(name), off = 0;
    const char *e;
    while ((e = ur_list_next(&off))) {
        if (strncmp(e, name, nlen) != 0 || e[nlen] != ':')
            continue;
        char ipath[PATH_MAX];
        int w = snprintf(ipath, sizeof ipath, "%s/%s", c->devices, e);
        if (w <= 0 || (size_t)w >= sizeof ipath)
            continue;
        int ifd = open(ipath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (ifd < 0)
            continue;
        int bound = 0;
        ssize_t n;
        while (!bound && (n = getdents64(ifd, hid, sizeof hid)) > 0) {
            for (ssize_t o = 0; o < n && !bound;) {
                struct dirent64 *d = (struct dirent64 *)(void *)(hid + o);
                o += d->d_reclen;
                if (strncmp(d->d_name, UR_HID_PREFIX, sizeof UR_HID_PREFIX - 1) != 0)
                    continue;
                char drv[PATH_MAX], real[PATH_MAX];
                w = snprintf(drv, sizeof drv, "%s/%s/driver", ipath, d->d_name);
                struct stat st;
                if (w <= 0 || (size_t)w >= sizeof drv || lstat(drv, &st) < 0 || !S_ISLNK(st.st_mode))
                    continue;
                const char *base = NULL;
                if (realpath(drv, real)) {
                    base = ur_basename(real);
                } else { /* Path.resolve() is not strict: fall back to the link text */
                    ssize_t l = readlink(drv, real, sizeof real - 1);
                    if (l > 0) {
                        real[l] = '\0';
                        while (l > 1 && real[l - 1] == '/')
                            real[--l] = '\0';
                        base = ur_basename(real);
                    }
                }
                bound = base && strcmp(base, "nintendo") == 0;
            }
        }
        close(ifd);
        if (bound)
            return 1;
    }
    return 0;
}

static ur_state *ur_find(ur_ctx *c, const char *key)
{
    for (int i = 0; i < UR_MAX_PORTS; i++)
        if (c->st[i].used && strcmp(c->st[i].key, key) == 0)
            return &c->st[i];
    return NULL;
}

static ur_state *ur_alloc(ur_ctx *c, const char *key, int64_t now)
{
    if (strlen(key) >= UR_KEY_MAX)
        return NULL;
    for (int i = 0; i < UR_MAX_PORTS; i++) {
        ur_state *s = &c->st[i];
        if (s->used)
            continue;
        memset(s, 0, sizeof *s);
        strcpy(s->key, key);
        s->used = 1;
        s->since = now;
        return s;
    }
    return NULL;
}

/* One pass of the Python main loop body (without the wait). */
static void ur_pass(ur_ctx *c, int64_t now)
{
    for (int i = 0; i < UR_MAX_PORTS; i++)
        c->st[i].seen = 0;
    int dfd = open(c->devices, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0 && ur_list_read(dfd) < 0)
        ur_list_len = 0;
    if (dfd < 0)
        ur_list_len = 0;

    size_t off = 0;
    const char *name;
    while (dfd >= 0 && (name = ur_list_next(&off))) {
        if (fnmatch("[0-9]*-[0-9]*", name, 0) != 0)
            continue;
        char rel[PATH_MAX], attr[64], path[PATH_MAX], port[PATH_MAX];
        if (snprintf(rel, sizeof rel, "%s/idVendor", name) >= (int)sizeof rel ||
            ur_read_attr(dfd, rel, attr, sizeof attr) < 0 || strcmp(attr, UR_VENDOR) != 0)
            continue;
        if (snprintf(rel, sizeof rel, "%s/idProduct", name) >= (int)sizeof rel ||
            ur_read_attr(dfd, rel, attr, sizeof attr) < 0 || strcmp(attr, UR_PRODUCT) != 0)
            continue;
        if (snprintf(path, sizeof path, "%s/%s/port", c->devices, name) >= (int)sizeof path ||
            !realpath(path, port))
            continue;
        struct stat st;
        if (snprintf(path, sizeof path, "%s/disable", port) >= (int)sizeof path ||
            stat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;

        ur_state *s = ur_find(c, port);
        if (ur_native_bound(c, name)) {
            if (s)
                s->used = 0;
            continue;
        }
        if (!s && !(s = ur_alloc(c, port, now)))
            continue;
        s->seen = 1;
        if (now - s->since < UR_UNBOUND_NS)
            continue;
        if (s->tries >= UR_MAX_RETRIES || now - s->last < UR_RETRY_NS)
            continue;
        s->tries++;
        s->last = now;
        fprintf(c->out, "Recovering unbound Nintendo Pro Controller on %s (attempt %d/%d)\n",
                ur_basename(port), s->tries, UR_MAX_RETRIES);
        fflush(c->out);
        char err[1024];
        if (c->cycle(c, port, err, sizeof err) < 0) {
            fprintf(c->out, "USB port recovery failed: %s\n", err);
            fflush(c->out);
        }
    }
    if (dfd >= 0)
        close(dfd);
    for (int i = 0; i < UR_MAX_PORTS; i++)
        if (c->st[i].used && !c->st[i].seen)
            c->st[i].used = 0;
}

/* Poll only while an unbound controller can still be retried. */
static int ur_pending(const ur_ctx *c)
{
    for (int i = 0; i < UR_MAX_PORTS; i++)
        if (c->st[i].used && c->st[i].tries < UR_MAX_RETRIES)
            return 1;
    return 0;
}

/* Path.write_text(text); CLAW_DRY_RUN prints instead. */
static int ur_write_text(ur_ctx *c, const char *path, const char *text, char *err, size_t size)
{
    ur_str e = { err, 0, size };
    if (size)
        err[0] = '\0';
    if (c->dry_run) {
        fprintf(c->out, "dry-run: would write %s to %s\n", text, path);
        fflush(c->out);
        return 0;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) {
        ur_oserror(&e, errno, path);
        return -1;
    }
    size_t len = strlen(text);
    ssize_t w;
    do w = write(fd, text, len); while (w < 0 && errno == EINTR);
    int werr = w < 0 ? errno : 0;
    if (close(fd) < 0 && !werr)
        werr = errno;
    if (werr) {
        ur_oserror(&e, werr, NULL);
        return -1;
    }
    return 0;
}

/* cycle_port(): write 1, sleep, and always write 0 (try/finally). */
static int ur_cycle_port(ur_ctx *c, const char *port, char *err, size_t size)
{
    char path[PATH_MAX], first[1024];
    if (snprintf(path, sizeof path, "%s/disable", port) >= (int)sizeof path) {
        ur_str e = { err, 0, size };
        ur_oserror(&e, ENAMETOOLONG, port);
        return -1;
    }
    int r1 = ur_write_text(c, path, "1", first, sizeof first);
    if (r1 == 0)
        ur_sleep_ns((int64_t)c->cycle_ms * 1000000LL);
    if (ur_write_text(c, path, "0", err, size) < 0)
        return -1;
    if (r1 < 0) {
        snprintf(err, size, "%s", first);
        return -1;
    }
    return 0;
}

static int ur_ctx_init(ur_ctx *c, const char *sysfs, int dry_run, FILE *out)
{
    memset(c, 0, sizeof *c);
    c->cycle = ur_cycle_port;
    c->out = out;
    c->dry_run = dry_run;
    c->cycle_ms = UR_CYCLE_MS;
    int w = snprintf(c->devices, sizeof c->devices, "%s/bus/usb/devices", sysfs);
    return w > 0 && (size_t)w < sizeof c->devices ? 0 : -1;
}

/* ---- uevents --------------------------------------------------------------- */

static int ur_uevent_has(const char *msg, size_t len, const char *field)
{
    size_t flen = strlen(field);
    const char *p = msg, *end = msg + len;
    while (p <= end) {
        const char *z = memchr(p, '\0', (size_t)(end - p));
        size_t seg = z ? (size_t)(z - p) : (size_t)(end - p);
        if (seg == flen && memcmp(p, field, flen) == 0)
            return 1;
        if (!z)
            break;
        p = z + 1;
    }
    return 0;
}

static int ur_uevent_relevant(const char *msg, size_t len)
{
    return ur_uevent_has(msg, len, "SUBSYSTEM=usb") || ur_uevent_has(msg, len, "SUBSYSTEM=hid");
}

static int ur_uevent_open(void)
{
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                    NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;
    struct sockaddr_nl sa = { .nl_family = AF_NETLINK, .nl_pid = 0, .nl_groups = 1 };
    if (bind(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* drain(): read queued uevents; 1 if a USB or HID device came or went. */
static int ur_drain(int fd)
{
    static char buf[65536];
    int hit = 0;
    for (int i = 0; i < 1024; i++) {
        ssize_t n = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) {
                hit = 1;
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return hit;
            return -1;
        }
        if (ur_uevent_relevant(buf, (size_t)n))
            hit = 1;
    }
    return hit;
}

static void ur_wait(int *nl, int pending)
{
    if (*nl < 0 || pending) {
        ur_sleep_ns(UR_POLL_NS);
        if (*nl >= 0 && ur_drain(*nl) < 0) {
            close(*nl);
            *nl = -1;
        }
        return;
    }
    for (;;) {
        struct pollfd p = { .fd = *nl, .events = POLLIN };
        int r = poll(&p, 1, -1);
        if (r < 0 && errno == EINTR)
            continue;
        int d = r < 0 ? -1 : ur_drain(*nl);
        if (d < 0) {
            close(*nl);
            *nl = -1;
            return;
        }
        if (d > 0)
            return;
    }
}

#ifdef CLAW_TEST
#define UR_MAIN ur_main
#else
#define UR_MAIN main
#endif

int UR_MAIN(void)
{
    static char outbuf[4096];
    static ur_ctx ctx;
    setvbuf(stdout, outbuf, _IOLBF, sizeof outbuf);
    const char *sysfs = getenv("CLAW_SYSFS_ROOT");
    const char *dry = getenv("CLAW_DRY_RUN");
    if (ur_ctx_init(&ctx, sysfs && *sysfs ? sysfs : "/sys",
                    dry && *dry && strcmp(dry, "0") != 0, stdout) < 0) {
        fputs("claw-usb-controller-recover: CLAW_SYSFS_ROOT too long\n", stderr);
        return 1;
    }
    int nl = ur_uevent_open();
    for (;;) {
        ur_pass(&ctx, ur_now_ns());
        ur_wait(&nl, ur_pending(&ctx));
    }
}
