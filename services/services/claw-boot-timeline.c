/* claw-boot-timeline: print this boot's timeline (seconds after kernel start)
 * and the firmware phase.
 *
 * Read-only. Process start times come from /proc/PID/stat; kernel marks from the
 * kernel log (/dev/kmsg, honouring `dmesg -C` like dmesg does, syslog(2) as
 * fallback); firmware times from the ACPI FPDT table the kernel exposes in
 * /sys/firmware/acpi/fpdt/boot. Output is identical to the former Python tool.
 *
 * Test overrides: CLAW_BOOT_TIMELINE_PROC (/proc), CLAW_BOOT_TIMELINE_KMSG (a
 * file of /dev/kmsg records), CLAW_BOOT_TIMELINE_FPDT, CLAW_BOOT_TIMELINE_STATE.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <unistd.h>

enum { RUNSVDIR, S6_SVSCAN, UDEVD, DBUS, SSHD, NETWORKMANAGER, LABWC, AUTOSTART, LAUNCHER, KEYS };
static const char *const KEY_NAMES[KEYS] = {
    "runsvdir", "s6-svscan", "udevd", "dbus-daemon", "sshd", "NetworkManager", "labwc",
    "autostart", "claw-launcher"};
static double first[KEYS];
static int seen[KEYS];

static const char *const PATTERNS[] = {"Run /init as init process", "EXT4-fs (nvme0n1p2): mounted"};
static double mark_at[2];
static int marked[2];

static char stat_buf[8192], cmd_buf[262144], line_buf[65536 + 16384];
static char klog_buf[4 << 20];

static const char *env_or(const char *name, const char *fallback)
{
    const char *value = getenv(name);
    return value ? value : fallback;
}

/* Reads a whole (small) file; returns bytes read or -1. */
static ssize_t read_file(const char *path, char *buf, size_t cap)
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

static void scan_processes(const char *proc, long hz)
{
    char path[4096];
    DIR *dir = opendir(proc);
    struct dirent *entry;
    if (!dir) {
        fprintf(stderr, "claw-boot-timeline: %s: %s\n", proc, strerror(errno));
        exit(1);
    }
    while ((entry = readdir(dir))) {
        const char *p = entry->d_name;
        while (*p >= '0' && *p <= '9') p++;
        if (*p || p == entry->d_name) continue;
        snprintf(path, sizeof path, "%s/%s/stat", proc, entry->d_name);
        ssize_t n = read_file(path, stat_buf, sizeof stat_buf - 1);
        if (n < 0) continue;
        stat_buf[n] = '\0';
        char *open_paren = strchr(stat_buf, '('), *close_paren = strrchr(stat_buf, ')');
        if (!open_paren || !close_paren || close_paren < open_paren) continue;
        *close_paren = '\0';
        const char *comm = open_paren + 1;
        char *field = close_paren + 1;
        unsigned long long ticks = 0;
        int found = 0;
        for (int i = 0; field; i++) {          /* split()[19] after ") ": starttime */
            while (*field == ' ' || *field == '\n') field++;
            if (i == 19) {
                char *end;
                ticks = strtoull(field, &end, 10);
                found = end != field;
                break;
            }
            field = strchr(field, ' ');
        }
        if (!found) continue;
        int key = -1;
        if (!strcmp(comm, "sh")) {
            snprintf(path, sizeof path, "%s/%s/cmdline", proc, entry->d_name);
            n = read_file(path, cmd_buf, sizeof cmd_buf);
            if (n < 0) continue;
            for (ssize_t i = 0; i < n; i++)
                if (!cmd_buf[i]) cmd_buf[i] = ' ';
            if (memmem(cmd_buf, (size_t)n, "labwc/autostart", 15) &&
                !memmem(cmd_buf, (size_t)n, "--remote-display", 16))
                key = AUTOSTART;
        }
        for (int k = 0; key < 0 && k < KEYS; k++)
            if (!strcmp(comm, KEY_NAMES[k])) key = k;
        if (key < 0) continue;
        const double start = (double)ticks / (double)hz;
        if (!seen[key] || start < first[key]) {
            first[key] = start;
            seen[key] = 1;
        }
    }
    closedir(dir);
}

static void mark(const char *message, size_t len, double when)
{
    for (int i = 0; i < 2; i++)
        if (!marked[i] && memmem(message, len, PATTERNS[i], strlen(PATTERNS[i]))) {
            marked[i] = 1;
            mark_at[i] = when;
        }
}

/* One /dev/kmsg line: "prio,seq,usec,flags[,...];message"; dictionary lines start with ' '. */
static void kmsg_line(const char *line, size_t len)
{
    const char *semi = memchr(line, ';', len);
    if (!len || line[0] == ' ' || !semi) return;
    const char *field = line;
    for (int i = 0; i < 2; i++) {
        field = memchr(field, ',', (size_t)(semi - field));
        if (!field) return;
        field++;
    }
    char *end;
    const unsigned long long usec = strtoull(field, &end, 10);
    if (end == field) return;
    mark(semi + 1, len - (size_t)(semi + 1 - line), (double)usec / 1e6);
}

static int read_kmsg(const char *path, int device)
{
    size_t have = 0;
    int fd;
    do fd = open(path, O_RDONLY | O_CLOEXEC | (device ? O_NONBLOCK : 0)); while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    if (device) lseek(fd, 0, SEEK_DATA);    /* start after the last `dmesg -C`, as dmesg does */
    for (unsigned records = 0; records < 65536 && !(marked[0] && marked[1]);) {
        ssize_t got = read(fd, line_buf + have, sizeof line_buf - have);
        if (got < 0 && (errno == EINTR || errno == EPIPE)) continue;   /* EPIPE: record overwritten */
        if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            close(fd);
            return -1;
        }
        if (got <= 0) break;
        have += (size_t)got;
        size_t start = 0;
        for (char *nl; (nl = memchr(line_buf + start, '\n', have - start)); start = (size_t)(nl - line_buf) + 1) {
            kmsg_line(line_buf + start, (size_t)(nl - line_buf) - start);
            records++;
            if (records >= 65536 || (marked[0] && marked[1])) { start = have; break; }
        }
        memmove(line_buf, line_buf + start, have - start);
        have -= start;
        if (have == sizeof line_buf) { kmsg_line(line_buf, have); have = 0; records++; }
    }
    if (have && !(marked[0] && marked[1])) kmsg_line(line_buf, have);
    close(fd);
    return marked[0] && marked[1] ? 0 : -1;
}

/* syslog(2) fallback, lines "<p>[    1.234567] message": the leftmost "[ digits ]"
 * followed by the pattern on the same line, as dmesg's output was searched. */
static void read_syslog(void)
{
    int size = klogctl(10, NULL, 0);                    /* SYSLOG_ACTION_SIZE_BUFFER */
    if (size <= 0) return;
    if ((size_t)size > sizeof klog_buf) size = sizeof klog_buf;
    int n = klogctl(3, klog_buf, size);                 /* SYSLOG_ACTION_READ_ALL */
    for (int start = 0; n > 0 && start < n;) {
        char *nl = memchr(klog_buf + start, '\n', (size_t)(n - start));
        const int end = nl ? (int)(nl - klog_buf) : n;
        for (int i = 0; i < 2; i++) {
            if (marked[i]) continue;
            for (int p = start; p < end; p++) {
                if (klog_buf[p] != '[') continue;
                int q = p + 1;
                while (q < end && (klog_buf[q] == ' ' || klog_buf[q] == '\t')) q++;
                const int digits = q;
                while (q < end && ((klog_buf[q] >= '0' && klog_buf[q] <= '9') || klog_buf[q] == '.')) q++;
                if (q == digits || q >= end || klog_buf[q] != ']') continue;
                if (!memmem(klog_buf + q + 1, (size_t)(end - q - 1), PATTERNS[i], strlen(PATTERNS[i]))) continue;
                marked[i] = 1;
                mark_at[i] = strtod(klog_buf + digits, NULL);
                break;
            }
        }
        start = end + 1;
    }
}

/* Unsigned firmware counter with optional whitespace, plus and digit separators. */
static int parse_int(char *s, unsigned long long *out)
{
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    if (*s == '-') return 0;
    char *end, *dst = s;
    for (char *p = s; *p; p++) {
        if (*p == '_' && p > s && p[-1] >= '0' && p[-1] <= '9' && p[1] >= '0' && p[1] <= '9') continue;
        *dst++ = *p;
    }
    *dst = '\0';
    errno = 0;
    *out = strtoull(s, &end, 10);
    if (errno || end == s) return 0;
    while (*end == ' ' || (*end >= '\t' && *end <= '\r')) end++;
    return !*end;
}

static void row(const char *name, int have, double value)
{
    if (have) printf("  %-28s %6.2f s\n", name, value);
    else printf("  %-28s   n/a\n", name);
}

int main(void)
{
    const char *proc = env_or("CLAW_BOOT_TIMELINE_PROC", "/proc");
    const char *kmsg = getenv("CLAW_BOOT_TIMELINE_KMSG");
    const char *fpdt = env_or("CLAW_BOOT_TIMELINE_FPDT", "/sys/firmware/acpi/fpdt/boot");
    char path[4096], init[512], text[256];
    struct stat st;

    scan_processes(proc, sysconf(_SC_CLK_TCK));
    /* boot-complete keeps only the two timing records in RAM, then clears the kernel log. */
    if (!kmsg && access("/run/claw-log/kmsg-timing", R_OK) == 0) kmsg = "/run/claw-log/kmsg-timing";
    if ((!kmsg || read_kmsg(kmsg, 0) < 0) && read_kmsg("/dev/kmsg", 1) < 0) read_syslog();

    snprintf(path, sizeof path, "%s/1/comm", proc);
    ssize_t n = read_file(path, init, sizeof init - 1);
    if (n < 0) {
        fprintf(stderr, "claw-boot-timeline: %s: %s\n", path, strerror(errno));
        return 1;
    }
    init[n] = '\0';
    char *init_name = init;
    while (*init_name == ' ' || (*init_name >= '\t' && *init_name <= '\r')) init_name++;
    for (size_t len = strlen(init_name);
         len && (init_name[len - 1] == ' ' || (init_name[len - 1] >= '\t' && init_name[len - 1] <= '\r'));)
        init_name[--len] = '\0';
    const int runit = !strcmp(init_name, "runit");

    printf("init: %s\n", init_name);
    row("initramfs /init", marked[0], mark_at[0]);
    row("root filesystem mounted", marked[1], mark_at[1]);
    row(runit ? "supervisor up (runsvdir)" : "supervisor up (s6-svscan)",
        seen[runit ? RUNSVDIR : S6_SVSCAN], first[runit ? RUNSVDIR : S6_SVSCAN]);
    row("udevd (real root)", seen[UDEVD], first[UDEVD]);
    for (int k = DBUS; k <= LAUNCHER; k++) row(KEY_NAMES[k], seen[k], first[k]);

    if (stat(fpdt, &st) == 0 && S_ISDIR(st.st_mode)) {
        static const char *const FIELDS[] = {"bootloader_load_ns", "bootloader_launch_ns", "exitbootservice_end_ns"};
        unsigned long long values[3] = {0, 0, 0};
        int seen_fpdt[3] = {0, 0, 0};
        DIR *dir = opendir(fpdt);
        struct dirent *entry;
        while (dir && (entry = readdir(dir))) {
            unsigned long long value;
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            snprintf(path, sizeof path, "%s/%s", fpdt, entry->d_name);
            n = read_file(path, text, sizeof text - 1);
            if (n >= 0) text[n] = '\0';
            if (n < 0 || !parse_int(text, &value)) {
                fprintf(stderr, "claw-boot-timeline: unreadable FPDT value %s\n", path);
                return 1;
            }
            for (int i = 0; i < 3; i++)
                if (!strcmp(entry->d_name, FIELDS[i])) { values[i] = value; seen_fpdt[i] = 1; }
        }
        if (!dir) {
            fprintf(stderr, "claw-boot-timeline: %s: %s\n", fpdt, strerror(errno));
            return 1;
        }
        closedir(dir);
        puts("firmware (FPDT, since reset):");
        row("bootloader loaded", seen_fpdt[0], (double)values[0] / 1e9);
        row("bootloader launched", seen_fpdt[1], (double)values[1] / 1e9);
        row("ExitBootServices", seen_fpdt[2], (double)values[2] / 1e9);
    }

    return 0;
}
