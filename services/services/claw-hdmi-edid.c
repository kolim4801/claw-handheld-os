/*
 * claw-hdmi-edid - apply the validated stereo HDMI profile when the USB-C/HDMI
 * adapter on DP-1 omits its EDID, and clear it again.  C17 port of the former
 * Python helper; same CLI, output words, messages and exit codes:
 *
 *   claw-hdmi-edid apply   prints already | native | applied
 *   claw-hdmi-edid clear   prints inactive | cleared
 *
 * Runs as root through `sudo -n`.  All paths are fixed at compile time; the
 * only environment input is CLAW_DRY_RUN=1, which prints every write instead
 * of performing it (reads still happen).
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-hdmi-edid claw-hdmi-edid.c
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/magic.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#define EDID_SIZE 256 /* two EDID blocks */
#define USAGE "usage: claw-hdmi-edid apply|clear"

struct edid_paths {
    const char *status;   /* connector status (sysfs) */
    const char *edid;     /* connector EDID (sysfs) */
    const char *override; /* debugfs edid_override */
    const char *profile;  /* validated two-block EDID */
    const char *marker;   /* "override active" marker */
    const char *debugfs;  /* mounted on demand; NULL = never mount (tests) */
};

static const struct edid_paths DEFAULT_PATHS = {
    .status = "/sys/class/drm/card0-DP-1/status",
    .edid = "/sys/class/drm/card0-DP-1/edid",
    .override = "/sys/kernel/debug/dri/0000:00:02.0/DP-1/edid_override",
    .profile = "/usr/local/share/claw/hdmi-1080p60-stereo.edid",
    .marker = "/run/claw-hdmi-edid-active",
    .debugfs = "/sys/kernel/debug",
};

/* Re-probe the connector; a callback so tests can simulate the kernel. */
typedef int (*reprobe_fn)(const struct edid_paths *paths, void *ctx);

static bool g_dry_run;
static char g_err[512];

static int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_err, sizeof g_err, fmt, ap);
    va_end(ap);
    return -1;
}

/* Python OSError text: "[Errno 2] No such file or directory: '/path'". */
static int fail_os(int err, const char *path)
{
    return fail("[Errno %d] %s: '%s'", err, strerror(err), path);
}

/* Read a whole file.  *len gets the full size even when it exceeds cap, so
 * callers can compare sizes; only the first cap bytes are stored. */
static int read_bytes(const char *path, unsigned char *buf, size_t cap, size_t *len)
{
    unsigned char sink[4096];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return fail_os(errno, path);
    size_t total = 0;
    for (;;) {
        unsigned char *dst = total < cap ? buf + total : sink;
        size_t room = total < cap ? cap - total : sizeof sink;
        ssize_t n = read(fd, dst, room);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            int err = errno;
            close(fd);
            return fail_os(err, path);
        }
        if (n == 0)
            break;
        total += (size_t)n;
    }
    close(fd);
    *len = total;
    return 0;
}

static bool py_isspace(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (c >= 0x1c && c <= 0x1f);
}

/* read_text().strip() == word */
static int text_equals(const char *path, const char *word, bool *equal)
{
    unsigned char buf[256];
    size_t len;
    if (read_bytes(path, buf, sizeof buf, &len) < 0)
        return -1;
    if (len > sizeof buf) {
        *equal = false;
        return 0;
    }
    size_t start = 0;
    while (start < len && py_isspace(buf[start]))
        start++;
    while (len > start && py_isspace(buf[len - 1]))
        len--;
    *equal = len - start == strlen(word) && memcmp(buf + start, word, len - start) == 0;
    return 0;
}

/* Path.write_bytes(): one open(O_TRUNC|O_CREAT) and a complete write. */
static int write_bytes(const char *path, const void *data, size_t len)
{
    if (g_dry_run) {
        printf("dry-run: write %zu bytes to %s\n", len, path);
        return 0;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0)
        return fail_os(errno, path);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, (const char *)data + off, len - off);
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

/* Path.touch(): bump the timestamp, or create the file. */
static int touch(const char *path)
{
    if (g_dry_run) {
        printf("dry-run: touch %s\n", path);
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

static int sysfs_reprobe(const struct edid_paths *paths, void *ctx)
{
    (void)ctx;
    return write_bytes(paths->status, "detect\n", 7);
}

/* Neither the s6 nor the runit boot mounts debugfs, which holds edid_override. */
static int ensure_debugfs(const struct edid_paths *p)
{
    struct statfs fs;
    if (!p->debugfs || (statfs(p->debugfs, &fs) == 0 && fs.f_type == DEBUGFS_MAGIC))
        return 0;
    if (g_dry_run) {
        printf("dry-run: mount debugfs on %s\n", p->debugfs);
        return 0;
    }
    if (mount("debugfs", p->debugfs, "debugfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
        return fail_os(errno, p->debugfs);
    return 0;
}

/* Returns "already", "native" or "applied"; NULL with g_err on failure. */
static const char *edid_apply(const struct edid_paths *p, reprobe_fn reprobe, void *ctx)
{
    unsigned char payload[EDID_SIZE], current[EDID_SIZE], over[EDID_SIZE];
    size_t payload_len, current_len, over_len;
    bool connected;

    if (text_equals(p->status, "connected", &connected) < 0)
        return NULL;
    if (!connected) {
        fail("HDMI connector is not connected");
        return NULL;
    }
    if (ensure_debugfs(p) < 0)
        return NULL;
    if (read_bytes(p->profile, payload, sizeof payload, &payload_len) < 0)
        return NULL;
    if (payload_len != EDID_SIZE) {
        fail("HDMI profile must contain two EDID blocks");
        return NULL;
    }
    if (read_bytes(p->edid, current, sizeof current, &current_len) < 0)
        return NULL;
    bool current_is_profile = current_len == EDID_SIZE && memcmp(current, payload, EDID_SIZE) == 0;
    if (current_is_profile) {
        if (read_bytes(p->override, over, sizeof over, &over_len) < 0)
            return NULL;
        if (over_len == EDID_SIZE && memcmp(over, payload, EDID_SIZE) == 0)
            return touch(p->marker) < 0 ? NULL : "already";
    }
    if (current_len && !current_is_profile)
        return "native";
    if (write_bytes(p->override, payload, EDID_SIZE) < 0 || reprobe(p, ctx) < 0)
        return NULL;
    if (read_bytes(p->edid, current, sizeof current, &current_len) < 0)
        return NULL;
    if (current_len != EDID_SIZE || memcmp(current, payload, EDID_SIZE) != 0) {
        if (write_bytes(p->override, "reset", 5) < 0 || reprobe(p, ctx) < 0)
            return NULL;
        fail("HDMI EDID override was not accepted");
        return NULL;
    }
    return touch(p->marker) < 0 ? NULL : "applied";
}

/* Returns "inactive" or "cleared"; NULL with g_err on failure. */
static const char *edid_clear(const struct edid_paths *p, reprobe_fn reprobe, void *ctx)
{
    struct stat st;
    bool connected;
    if (stat(p->marker, &st) != 0)
        return "inactive";
    if (ensure_debugfs(p) < 0 || write_bytes(p->override, "reset", 5) < 0)
        return NULL;
    if (text_equals(p->status, "connected", &connected) < 0)
        return NULL;
    if (connected && reprobe(p, ctx) < 0)
        return NULL;
    if (g_dry_run)
        printf("dry-run: unlink %s\n", p->marker);
    else if (unlink(p->marker) < 0) {
        fail_os(errno, p->marker);
        return NULL;
    }
    return "cleared";
}

static int claw_main(int argc, char **argv)
{
    const char *dry = getenv("CLAW_DRY_RUN");
    g_dry_run = dry && *dry && strcmp(dry, "0") != 0;

    const char *result;
    if (argc == 2 && strcmp(argv[1], "apply") == 0)
        result = edid_apply(&DEFAULT_PATHS, sysfs_reprobe, NULL);
    else if (argc == 2 && strcmp(argv[1], "clear") == 0)
        result = edid_clear(&DEFAULT_PATHS, sysfs_reprobe, NULL);
    else {
        fputs(USAGE "\n", stderr);
        return 1;
    }
    if (!result) {
        fflush(stdout);
        fprintf(stderr, "%s\n", g_err);
        return 1;
    }
    printf("%s\n", result);
    return fflush(stdout) == 0 ? 0 : 1;
}

#ifndef CLAW_TEST
int main(int argc, char **argv)
{
    return claw_main(argc, argv);
}
#endif
