#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

enum mode { MODE_IDLE, MODE_GAME, MODE_TURBO };
struct held { pid_t pid, holder; enum mode mode; unsigned long long pid_start, holder_start; };
struct profile { const char *name, *epp, *turbo, *boost, *pl1, *pl2, *g0max, *g1max; };
static const struct profile profiles[] = {
    {"idle", "power", "1", "0", "8000000", "12000000", "800", "600"},
    {"game", "balance_power", "1", "0", "12000000", "16000000", "1350", "900"},
    {"game-turbo", "balance_power", "0", "1", "15000000", "20000000", "1650", "1100"}
};
static volatile sig_atomic_t stopping;

static volatile sig_atomic_t waiting_fd = -1;

static void on_signal(int sig)
{
    (void)sig;
    int saved = errno;
    stopping = 1;
    /* Also wake a poll entered just after the stop flag was checked. */
    if (waiting_fd >= 0) {
        close(waiting_fd);
        waiting_fd = -1;
    }
    errno = saved;
}
static int write_value(const char *path, const char *value)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t n = strlen(value);
    ssize_t w = write(fd, value, n);
    int rc = (w == (ssize_t)n) ? 0 : -1;
    int saved = w >= 0 && rc != 0 ? EIO : errno;
    if (close(fd) != 0) { rc = -1; saved = errno; }
    if (rc != 0) errno = saved;
    return rc;
}
static int write_state_file(const char *path, const char *val)
{
    char temporary[512];
    if (snprintf(temporary, sizeof temporary, "%s.tmp", path) >= (int)sizeof temporary) { errno = ENAMETOOLONG; return -1; }
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    size_t len = strlen(val);
    size_t off = 0;
    int rc = fchmod(fd, 0644);
    while (rc == 0 && off < len) {
        ssize_t n = write(fd, val + off, len - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { if (n == 0) errno = EIO; rc = -1; break; }
        off += (size_t)n;
    }
    int saved = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; saved = errno; }
    if (rc == 0 && rename(temporary, path) != 0) { rc = -1; saved = errno; }
    if (rc != 0) { unlink(temporary); errno = saved; }
    return rc;
}
static int read_value(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1);
    int saved = n == 0 ? EIO : errno;
    close(fd);
    errno = saved;
    if (n <= 0) return -1;
    buf[n] = '\0';
    buf[strcspn(buf, "\r\n")] = '\0';
    return 0;
}
struct profile_change { char path[256], prev[128]; };
struct rollback { size_t count; struct profile_change changes[32 + 2 + 4 + 6]; };

static int profile_write(struct rollback *log, const char *path, const char *value)
{
    if (log->count >= sizeof(log->changes) / sizeof(log->changes[0])) return -1;
    struct profile_change *change = &log->changes[log->count];
    if (read_value(path, change->prev, sizeof(change->prev)) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!change->prev[0] || strlen(change->prev) == sizeof(change->prev) - 1) return -1;
    snprintf(change->path, sizeof(change->path), "%s", path);
    log->count++;
    return write_value(path, value);
}
static int apply_profile(const struct profile *p)
{
    struct rollback log = { .count = 0 };
    char path[256];
    for (int i = 0; i < 32; ++i)
    {
        (void)snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/energy_performance_preference", i);
        if (profile_write(&log, path, p->epp) != 0) goto rollback;
    }
    if (profile_write(&log, "/sys/devices/system/cpu/intel_pstate/no_turbo", p->turbo) != 0) goto rollback;
    if (profile_write(&log, "/sys/devices/system/cpu/intel_pstate/hwp_dynamic_boost", p->boost) != 0) goto rollback;
    const char *domains[] = {"/sys/class/powercap/intel-rapl/intel-rapl:0", "/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0"};
    for (size_t i = 0; i < 2; ++i) {
        (void)snprintf(path, sizeof(path), "%s/constraint_0_power_limit_uw", domains[i]);
        if (profile_write(&log, path, p->pl1) != 0) goto rollback;
        (void)snprintf(path, sizeof(path), "%s/constraint_1_power_limit_uw", domains[i]);
        if (profile_write(&log, path, p->pl2) != 0) goto rollback;
    }
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt0/freq0/power_profile", "power_saving") != 0) goto rollback;
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt0/freq0/min_freq", "100") != 0) goto rollback;
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt0/freq0/max_freq", p->g0max) != 0) goto rollback;
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt1/freq0/power_profile", "power_saving") != 0) goto rollback;
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt1/freq0/min_freq", "100") != 0) goto rollback;
    if (profile_write(&log, "/sys/class/drm/card0/device/tile0/gt1/freq0/max_freq", p->g1max) != 0) goto rollback;
    if (write_state_file("/run/claw-power-mode.current", p->name) == 0) return 0;
rollback:
    while (log.count) {
        struct profile_change *change = &log.changes[--log.count];
        if (write_value(change->path, change->prev) < 0) perror(change->path);
    }
    return -1;
}
static int parse_mode(const char *s, enum mode *m)
{
    if (strcmp(s, "idle") == 0) *m = MODE_IDLE;
    else if (strcmp(s, "game") == 0) *m = MODE_GAME;
    else if (strcmp(s, "game-turbo") == 0) *m = MODE_TURBO;
    else return -1;
    return 0;
}
static const struct profile *profile_for(enum mode m) { return &profiles[(int)m]; }
static int lock_file(int nowait)
{
    int fd = open("/run/claw-power-mode.lock", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | (nowait ? LOCK_NB : 0)) != 0) {
        int busy = nowait && (errno == EWOULDBLOCK || errno == EAGAIN);
        close(fd);
        return busy ? -3 : -1;
    }
    return fd;
}
static ssize_t read_held(struct held *v, size_t cap)
{
    FILE *f = fopen("/run/claw-power-mode.pids", "r");
    if (!f) return errno == ENOENT ? 0 : -1;
    size_t n = 0;
    char line[128], mode[32], extra;
    long p, h;
    unsigned long long ps, hs;
    while (fgets(line, sizeof(line), f) && n < cap) {
        if (sscanf(line, "%ld %llu %ld %llu %31s %c", &p, &ps, &h, &hs, mode, &extra) != 5 ||
            p <= 0 || p > 2147483647L || h <= 0 || h > 2147483647L) continue;
        enum mode m;
        if (parse_mode(mode, &m) == 0) v[n++] = (struct held){(pid_t)p, (pid_t)h, m, ps, hs};
    }
    int failed = ferror(f);
    fclose(f);
    return failed ? -1 : (ssize_t)n;
}
/* 0: valid start time, -1: unknown, -2: gone or dead. */
static int live_start(pid_t pid, unsigned long long *start)
{
    char path[64], buf[4096], *save, *end;
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
    /* The command name may contain newlines and parentheses. */
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT || errno == ESRCH ? -2 : -1;
    ssize_t len;
    do len = read(fd, buf, sizeof buf - 1); while (len < 0 && errno == EINTR);
    int err = errno;
    close(fd);
    if (len < 0) return err == ENOENT || err == ESRCH ? -2 : -1;
    buf[len] = '\0';
    char *p = strrchr(buf, ')');
    if (!p || p[1] != ' ' || !p[2] || p[3] != ' ') return -1;
    if (p[2] == 'Z' || p[2] == 'X') return -2;
    p = strtok_r(p + 4, " \n", &save);
    for (int field = 4; p && field < 22; ++field) p = strtok_r(NULL, " \n", &save);
    if (!p) return -1;
    errno = 0;
    *start = strtoull(p, &end, 10);
    return errno || *end ? -1 : 0;
}
static int pid_alive(pid_t pid, unsigned long long expected)
{
    unsigned long long start;
    int rc = live_start(pid, &start);
    return rc == -1 || (rc == 0 && start == expected);
}
static size_t prune(struct held *v, size_t n)
{
    size_t out = 0;
    for (size_t i = 0; i < n; ++i) {
        if (pid_alive(v[i].pid, v[i].pid_start) &&
            pid_alive(v[i].holder, v[i].holder_start)) v[out++] = v[i];
    }
    return out;
}
static int save_held(const struct held *v, size_t n)
{
    const char *temporary = "/run/claw-power-mode.pids.tmp";
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    if (fchmod(fd, 0644) != 0) { close(fd); (void)unlink(temporary); return -1; }
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); (void)unlink(temporary); return -1; }
    for (size_t i = 0; i < n; ++i)
        fprintf(f, "%ld %llu %ld %llu %s\n", (long)v[i].pid, v[i].pid_start,
                (long)v[i].holder, v[i].holder_start, profile_for(v[i].mode)->name);
    int rc = ferror(f) ? -1 : 0;
    if (fflush(f) != 0 || fsync(fd) != 0) rc = -1;
    if (fclose(f) != 0) rc = -1;
    if (rc == 0 && rename(temporary, "/run/claw-power-mode.pids") != 0) rc = -1;
    if (rc != 0) (void)unlink(temporary);
    return rc;
}
static enum mode highest(const struct held *v, size_t n)
{
    enum mode m = MODE_IDLE;
    for (size_t i = 0; i < n; ++i) if (v[i].mode > m) m = v[i].mode;
    return m;
}
static int pid_uid(pid_t pid, uid_t *uid)
{
    char path[64], line[256];
    (void)snprintf(path, sizeof(path), "/proc/%ld/status", (long)pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "Uid:", 4) == 0) {
            unsigned long u;
            if (sscanf(line + 4, "%lu", &u) == 1) { *uid = (uid_t)u; found = 1; }
            break;
        }
    }
    fclose(f);
    return found ? 0 : -1;
}
static int driver_allowed(const char *s)
{
    static const char *names[] = {"nvme", "iwlwifi", "proc_thermal_pci", "intel_vsec", "intel_pmc_ssram_telemetry", "intel-spi", "i801_smbus", "xhci_hcd", "snd_sof_pci_intel_lnl"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) if (strcmp(s, names[i]) == 0) return 1;
    return 0;
}
static int reconcile_locked(int if_stale)
{
    struct held held[4096];
    ssize_t count = read_held(held, sizeof(held) / sizeof(held[0]));
    if (count < 0) return -1;
    size_t n = prune(held, (size_t)count);
    if (if_stale && n == (size_t)count) return 0;
    if (apply_profile(profile_for(highest(held, n))) != 0) return -1;
    return save_held(held, n);
}
static int boot_setup(void)
{
    int lock = lock_file(0);
    if (lock < 0) return -1;
    DIR *d = opendir("/sys/bus/pci/devices");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char base[320], path[512], target[512], val[64];
            int len = snprintf(base, sizeof(base), "/sys/bus/pci/devices/%s", e->d_name);
            if (len < 0 || (size_t)len >= sizeof(base)) continue;
            (void)snprintf(path, sizeof(path), "%s/driver", base);
            ssize_t n = readlink(path, target, sizeof(target) - 1);
            int allow = 0;
            if (n >= 0) {
                target[n] = '\0';
                const char *name = strrchr(target, '/');
                allow = driver_allowed(name ? name + 1 : target);
            } else {
                (void)snprintf(path, sizeof(path), "%s/vendor", base);
                if (strcmp(e->d_name, "0000:00:00.0") != 0 && read_value(path, val, sizeof(val)) == 0 && strcmp(val, "0x8086") == 0) allow = 1;
            }
            if (allow) { (void)snprintf(path, sizeof(path), "%s/power/control", base); (void)write_value(path, "auto"); }
        }
        closedir(d);
    }
    d = opendir("/sys/bus/usb/devices");
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char path[512], product[256];
            (void)snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/product", e->d_name);
            if (read_value(path, product, sizeof(product)) != 0) continue;
            const char *ctl = NULL;
            if (strstr(product, "xHCI Host Controller") || strstr(product, "Goodix") || strstr(product, "Fingerprint")) ctl = "auto";
            if (strstr(product, "Xbox360")) ctl = "on";
            if (ctl) { (void)snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/power/control", e->d_name); (void)write_value(path, ctl); }
        }
        closedir(d);
    }
    (void)write_value("/sys/block/nvme0n1/queue/read_ahead_kb", "512");
    (void)write_value("/sys/block/nvme0n1/queue/rq_affinity", "2");
    (void)write_value("/sys/module/snd_hda_intel/parameters/power_save", "1");
    (void)write_value("/sys/module/snd_hda_intel/parameters/power_save_controller", "Y");
    int rc = reconcile_locked(0);
    close(lock);
    return rc;
}
static void print_value(const char *label, const char *path, const char *suffix)
{
    char b[128];
    if (read_value(path, b, sizeof(b)) == 0) printf("%s: %s%s\n", label, b, suffix);
    else printf("%s: unavailable\n", label);
}
static int read_micro(const char *path, double *value)
{
    char buf[64], *end;
    if (read_value(path, buf, sizeof(buf)) != 0) return -1;
    errno = 0;
    long long n = strtoll(buf, &end, 10);
    if (errno || end == buf || *end) return -1;
    *value = (double)n;
    return 0;
}
static void status(void)
{
    char b[128];
    if (read_value("/run/claw-power-mode.current", b, sizeof(b)) == 0) printf("mode: %s\n", b);
    else puts("mode: unavailable");
    struct held v[4096];
    ssize_t count = read_held(v, sizeof(v) / sizeof(v[0]));
    size_t n = count < 0 ? 0 : prune(v, (size_t)count);
    printf("held:");
    if (count < 0) printf(" unavailable");
    else if (!n) printf(" none");
    for (size_t i = 0; i < n; ++i) printf(" %ld(%s)", (long)v[i].pid, profile_for(v[i].mode)->name);
    putchar('\n');
    print_value("cpu0 EPP", "/sys/devices/system/cpu/cpu0/cpufreq/energy_performance_preference", "");
    print_value("no_turbo", "/sys/devices/system/cpu/intel_pstate/no_turbo", "");
    const char *dom[] = {"/sys/class/powercap/intel-rapl/intel-rapl:0", "/sys/class/powercap/intel-rapl-mmio/intel-rapl-mmio:0"};
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            char path[256];
            double limit;
            snprintf(path, sizeof(path), "%s/constraint_%d_power_limit_uw", dom[i], j);
            printf("RAPL%d PL%d: ", i, j + 1);
            if (read_micro(path, &limit) == 0) printf("%.1f W\n", limit / 1e6);
            else puts("unavailable");
        }
    }
    for (int g = 0; g < 2; ++g) {
        char p[256], label[64];
        (void)snprintf(p, sizeof(p), "/sys/class/drm/card0/device/tile0/gt%d/freq0/power_profile", g); (void)snprintf(label, sizeof(label), "gt%d profile", g); print_value(label, p, "");
        (void)snprintf(p, sizeof(p), "/sys/class/drm/card0/device/tile0/gt%d/freq0/min_freq", g); (void)snprintf(label, sizeof(label), "gt%d min", g); print_value(label, p, " MHz");
        (void)snprintf(p, sizeof(p), "/sys/class/drm/card0/device/tile0/gt%d/freq0/max_freq", g); (void)snprintf(label, sizeof(label), "gt%d max", g); print_value(label, p, " MHz");
        (void)snprintf(p, sizeof(p), "/sys/class/drm/card0/device/tile0/gt%d/freq0/act_freq", g); (void)snprintf(label, sizeof(label), "gt%d actual", g); print_value(label, p, " MHz");
    }
    double current, voltage, power;
    if (read_micro("/sys/class/power_supply/BAT1/current_now", &current) == 0 &&
        read_micro("/sys/class/power_supply/BAT1/voltage_now", &voltage) == 0)
        printf("BAT1 power: %.3f W\n", current * voltage / 1e12);
    else if (read_micro("/sys/class/power_supply/BAT1/power_now", &power) == 0)
        printf("BAT1 power: %.3f W\n", power / 1e6);
    else puts("BAT1 power: unavailable");
}
static int parse_pid(const char *s, pid_t *out)
{
    char *end;
    errno = 0;
    long x = strtol(s, &end, 10);
    if (errno || *s == '\0' || *end != '\0' || x <= 0 || x > 2147483647L) return -1;
    *out = (pid_t)x;
    return 0;
}
static int close_inherited(int pfd, int notify)
{
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        struct dirent *entry;
        for (errno = 0; (entry = readdir(dir)); errno = 0) {
            int fd = atoi(entry->d_name);
            if (fd >= 3 && fd != dirfd(dir) && fd != pfd && fd != notify) close(fd);
        }
        int failed = errno;
        closedir(dir);
        if (!failed) return 0;
    }
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0) return -1;
    for (long fd = 3; fd < limit; ++fd)
        if (fd != pfd && fd != notify) close((int)fd);
    return 0;
}
static int hold_mode(enum mode mode, int background, pid_t target)
{
    /* Keep the pidfd and pipe above the standard descriptors. */
    for (int i = 0; background && i < 3; ++i) {
        if (fcntl(i, F_GETFD) < 0 && open("/dev/null", O_RDWR) != i) return 1;
    }
    int pfd = (int)syscall(SYS_pidfd_open, target, 0);
    if (pfd < 0) { perror("pidfd_open"); return 1; }
    int pipefd[2] = {-1, -1};
    if (background && pipe2(pipefd, O_CLOEXEC) != 0) { perror("pipe2"); close(pfd); return 1; }
    pid_t holder = getpid();
    if (background) {
        pid_t child = fork();
        if (child < 0) { perror("fork"); close(pfd); close(pipefd[0]); close(pipefd[1]); return 1; }
        if (child > 0) {
            close(pipefd[1]);
            char c;
            ssize_t n;
            do { n = read(pipefd[0], &c, 1); } while (n < 0 && errno == EINTR);
            close(pipefd[0]); close(pfd);
            return n == 1 && c == 'O' ? 0 : 1;
        }
        /* The detached holder is the process that owns this hold record. */
        holder = getpid();
        close(pipefd[0]);
        if (setsid() < 0) return 1;
        int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (fd < 0) return 1;
        for (int i = 0; i < 3; ++i)
            if (dup2(fd, i) < 0) return 1;
        close(fd);
        if (close_inherited(pfd, pipefd[1]) != 0) return 1;
        if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) return 1;
    }
    struct sigaction action = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGTERM);
    sigaddset(&action.sa_mask, SIGINT);
    sigaddset(&action.sa_mask, SIGHUP);
    sigaddset(&action.sa_mask, SIGQUIT);
    if (sigaction(SIGTERM, &action, NULL) < 0 ||
        sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGHUP, &action, NULL) < 0 ||
        sigaction(SIGQUIT, &action, NULL) < 0 ||
        sigprocmask(SIG_UNBLOCK, &action.sa_mask, NULL) < 0) return 1;
    int lock = lock_file(0);
    if (lock < 0) return 1;
    struct held v[4096];
    ssize_t count = read_held(v, sizeof(v) / sizeof(v[0]));
    if (count < 0) { close(lock); return 1; }
    struct held orig_v[4096];
    size_t orig_n = (size_t)count;
    memcpy(orig_v, v, orig_n * sizeof(*v));
    size_t n = prune(v, orig_n);
    if (n == sizeof(v) / sizeof(v[0])) { close(lock); return 1; }
    struct pollfd check = { .fd = pfd, .events = POLLIN };
    uid_t caller = getuid(), owner;
    if (poll(&check, 1, 0) != 0 ||
        (caller != 0 && (pid_uid(target, &owner) != 0 || owner != caller)) ||
        live_start(target, &v[n].pid_start) || live_start(holder, &v[n].holder_start) ||
        poll(&check, 1, 0) != 0) { close(lock); return 1; }
    v[n].pid = target;
    v[n].holder = holder;
    v[n++].mode = mode;
    if (save_held(v, n) != 0) { close(lock); return 1; }
    if (apply_profile(profile_for(highest(v, n))) != 0) {
        if (save_held(orig_v, orig_n) != 0) fputs("cannot restore holds\n", stderr);
        close(lock);
        close(pfd);
        if (background) close(pipefd[1]);
        return 1;
    }
    (void)flock(lock, LOCK_UN); close(lock);
    if (background) {
        if (write(pipefd[1], "O", 1) != 1) stopping = 1;
        close(pipefd[1]);
    }
    struct pollfd pollfd = {pfd, POLLIN, 0};
    waiting_fd = pfd;
    while (!stopping) {
        int r = poll(&pollfd, 1, -1);
        if (r > 0 || (r < 0 && errno != EINTR)) break;
    }
    if (sigprocmask(SIG_BLOCK, &action.sa_mask, NULL) < 0) return 1;
    if (waiting_fd >= 0) close(pfd);
    waiting_fd = -1;
    lock = lock_file(0);
    if (lock < 0) return 1;
    count = read_held(v, sizeof(v) / sizeof(v[0]));
    if (count < 0) { close(lock); return 1; }
    n = (size_t)count;
    size_t out = 0;
    for (size_t i = 0; i < n; ++i) if (v[i].pid != target || v[i].holder != holder) v[out++] = v[i];
    n = prune(v, out);
    int result = apply_profile(profile_for(highest(v, n)));
    if (result == 0) result = save_held(v, n);
    close(lock);
    return result != 0;
}
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    uid_t caller = getuid();
    if (caller != 0 && caller != 1000) return 1;
    if (argc >= 2 && strcmp(argv[1], "boot") == 0) {
        if (caller != 0) return 1;
        if (argc != 2) return 2;
        return boot_setup() != 0;
    }
    if ((strcmp(argv[1], "reconcile") == 0 &&
         (argc == 2 || (argc == 3 && strcmp(argv[2], "--nowait") == 0) ||
          (argc == 4 && strcmp(argv[2], "--nowait") == 0 && strcmp(argv[3], "--if-stale") == 0))) ||
        (argc == 2 && strcmp(argv[1], "idle") == 0)) {
        int nowait = argc >= 3 && strcmp(argv[2], "--nowait") == 0;
        int if_stale = argc == 4 && strcmp(argv[3], "--if-stale") == 0;
        int lock = lock_file(nowait);
        if (lock < 0) return -lock;
        int rc = reconcile_locked(if_stale);
        close(lock);
        return rc != 0;
    }
    if (argc == 2 && (strcmp(argv[1], "game") == 0 || strcmp(argv[1], "game-turbo") == 0)) {
        int lock = lock_file(0);
        if (lock < 0) return 1;
        struct held v[4096];
        ssize_t count = read_held(v, sizeof(v) / sizeof(v[0]));
        if (count < 0) { close(lock); return 1; }
        size_t n = prune(v, (size_t)count);
        enum mode mode = highest(v, n);
        if (mode < MODE_GAME) mode = MODE_GAME;
        if (strcmp(argv[1], "game-turbo") == 0) mode = MODE_TURBO;
        int rc = apply_profile(profile_for(mode));
        close(lock);
        return rc != 0;
    }
    if (argc == 2 && strcmp(argv[1], "status") == 0) { status(); return 0; }
    if (argc >= 2 && (strcmp(argv[1], "hold") == 0 || strcmp(argv[1], "hold-turbo") == 0)) {
        enum mode mode = strcmp(argv[1], "hold") == 0 ? MODE_GAME : MODE_TURBO;
        int bg = 0, idx = 2;
        if (idx < argc && strcmp(argv[idx], "--bg") == 0) { bg = 1; ++idx; }
        if (argc - idx > 1) return 2;
        pid_t target = getppid();
        if (idx < argc && parse_pid(argv[idx], &target) != 0) return 2;
        return hold_mode(mode, bg, target);
    }
    return 2;
}
