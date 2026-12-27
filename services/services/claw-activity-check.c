/* claw-activity-check: read-only game/session activity snapshot for claw-auto-update.
 *
 *   claw-activity-check PROC_ROOT INHIBIT_LOCK   exit 0 idle, 75 defer (prints the reason)
 *   claw-activity-check --init-gate PATH         create/repair the gameplay gate file
 *
 * A C port of the two python3 heredocs in /usr/local/sbin/claw-auto-update
 * (--check-idle and initialize_gate) with the same decisions, scan order,
 * limits and messages. Python exception class names in messages are derived
 * from errno exactly as CPython maps OSError subclasses. Any uncertainty defers.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define PATH_CAP 8192

static const char *const HELPERS[] = {
    "steam", "steamwebhelper", "steamservice", "steamerrorreport", "steam-runtime-l",
    "bwrap", "pv-bwrap", "srt-bwrap", "reaper", "wineserver", "wineserver64",
    "services.exe", "explorer.exe", "winedevice.exe", "rpcss.exe", "plugplay.exe",
    "svchost.exe", "conhost.exe", "rundll32.exe", "crashpad_handler", NULL};
static const char *const WINE_IMAGES[] = {"wine", "wine64", "wine-preloader", "wine64-preloader", NULL};
/* Lutris's sysoptions.py defaults game_path to ~/Games; also its user data games dir. */
static const char *const GAME_ROOTS[] = {"/home/claw/Games/", "/home/claw/.local/share/lutris/games/", NULL};
/* Checked on the device: /proc/PID/exe identifies the image, not comm/argv aliases. */
static const char *const ORDINARY_IMAGES[] = {"/usr/lib/firefox/firefox", "/opt/claw-sdl-launcher/build/claw-launcher", NULL};
static const char *const HELPER_ROOTS[] = {
    "/usr/bin/", "/usr/sbin/", "/usr/lib/", "/usr/libexec/",
    "/home/claw/.local/share/Steam/ubuntu12_32/",
    "/home/claw/.local/share/Steam/ubuntu12_64/",
    "/home/claw/.local/share/Steam/steamapps/common/Proton - Experimental/files/bin/",
    "/home/claw/.local/share/lutris/runners/wine/", NULL};
static const char *const HELPER_PREFIXES[] = {"steam-runtime", "pressure-vessel", "xdg-", NULL};
static const char *const EMULATORS[] = {
    "retroarch", "dolphin-emu", "dolphin-emu-nogui", "mgba", "mgba-qt",
    "ppssppsdl", "ppssppqt", "ppsspp", "eden", "yuzu", "suyu", "ryujinx", NULL};
static const char *const CONTENT_SUFFIXES[] = {
    ".gb", ".gbc", ".gba", ".n64", ".z64", ".v64", ".nds", ".nes", ".sfc", ".smc",
    ".cue", ".bin", ".iso", ".rvz", ".gcm", ".wbfs", ".dol", ".ciso", ".wad",
    ".xci", ".nsp", ".chd", ".pbp", ".cso", ".elf", ".rom", ".zip", NULL};
static const char *const CONFIG_OPTIONS[] = {
    "-b", "--bios", "-L", "--libretro", "-c", "--config", "--appendconfig", "-u", "--user", NULL};

static char stat_buf[4096 + 1], cmd_buf[16384 + 1], comm_buf[256 + 1], env_buf[131072 + 1];
static char image[PATH_CAP], image_name[PATH_CAP], executable[16384 + 1], name_buf[16384 + 1];
static char path[PATH_CAP];

static __attribute__((noreturn)) void defer(const char *reason)
{
    printf("Deferred: %s\n", reason);
    exit(75);
}

/* CPython's errno -> OSError subclass mapping (Objects/exceptions.c). */
static const char *error_name(int err)
{
    switch (err) {
    case EAGAIN: case EALREADY: case EINPROGRESS: return "BlockingIOError";
    case ECHILD: return "ChildProcessError";
    case EPIPE: case ESHUTDOWN: return "BrokenPipeError";
    case ECONNABORTED: return "ConnectionAbortedError";
    case ECONNREFUSED: return "ConnectionRefusedError";
    case ECONNRESET: return "ConnectionResetError";
    case EEXIST: return "FileExistsError";
    case ENOENT: return "FileNotFoundError";
    case EISDIR: return "IsADirectoryError";
    case ENOTDIR: return "NotADirectoryError";
    case EINTR: return "InterruptedError";
    case EACCES: case EPERM: return "PermissionError";
    case ESRCH: return "ProcessLookupError";
    case ETIMEDOUT: return "TimeoutError";
    default: return "OSError";
    }
}

static __attribute__((noreturn)) void inspect_failed(const char *name)
{
    printf("Deferred: game activity could not be inspected safely (%s)\n", name);
    exit(75);
}

static int in_list(const char *s, const char *const *list)
{
    for (; *list; list++)
        if (!strcmp(s, *list)) return 1;
    return 0;
}

static int starts_with_any(const char *s, const char *const *list)
{
    for (; *list; list++)
        if (!strncmp(s, *list, strlen(*list))) return 1;
    return 0;
}

static int ends_with(const char *s, const char *suffix)
{
    const size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !memcmp(s + n - m, suffix, m);
}

/* basename(): last component after '/' or '\\', ASCII-lowercased. Python's
 * str.lower() differs only for U+212A and U+0130, neither of which can turn a
 * name into one of the ASCII names compared here. */
static void basename_lower(const char *value, char *out, size_t cap)
{
    if (!cap) return;
    const char *last = value;
    for (const char *p = value; *p; p++)
        if (*p == '/' || *p == '\\') last = p + 1;
    size_t n = 0;
    for (; *last && n < cap - 1; last++, n++)
        out[n] = (*last >= 'A' && *last <= 'Z') ? *last + 32 : *last;
    out[n] = '\0';
}

/* Python 3.14 PurePath.suffix of a single component. */
static const char *suffix(const char *name)
{
    while (*name == '.') name++;
    const char *dot = strrchr(name, '.');
    return dot ? dot : "";
}

static int is_content(const char *value)
{
    static char name[PATH_CAP > 16385 ? PATH_CAP : 16385];
    basename_lower(value, name, sizeof name);
    const size_t n = strlen(name), d = sizeof " (deleted)" - 1;
    if (n >= d && !memcmp(name + n - d, " (deleted)", d)) name[n - d] = '\0';
    if (!in_list(suffix(name), CONTENT_SUFFIXES) || strstr(name, "firmware")) return 0;
    for (const char *p = value; (p = strcasestr(p, "bios")); p += 4)
        if ((p == value || p[-1] == '/' || p[-1] == '\\') && (p[4] == '/' || p[4] == '\\')) return 0;
    for (const char *p = name; (p = strstr(p, "bios")); p += 4)
        if ((p == name || !isalnum((unsigned char)p[-1])) && !isalnum((unsigned char)p[4])) return 0;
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

/* Reads at most limit + 1 bytes; returns 0 or an errno. Oversized data defers. */
static int read_limited(const char *pid, const char *file, char *buf, size_t limit, size_t *len)
{
    int fd;
    if ((size_t)snprintf(path, sizeof path, "%s/%s", pid, file) >= sizeof path) return ENAMETOOLONG;
    do fd = open(path, O_RDONLY | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0) return errno;
    *len = 0;
    while (*len < limit + 1) {
        ssize_t got = read(fd, buf + *len, limit + 1 - *len);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) { int err = errno; close(fd); return err; }
        if (got == 0) break;
        *len += (size_t)got;
    }
    close(fd);
    if (*len > limit) defer("process data exceeds the safe inspection limit");
    buf[*len] = '\0';
    return 0;
}

/* FileNotFoundError/ProcessLookupError: the process exited during the snapshot. */
#define CHECK(call) do { int err_ = (call); if (err_) { if (err_ == ENOENT || err_ == ESRCH) return; inspect_failed(error_name(err_)); } } while (0)

static ssize_t mapped_image(const char *file, int emulator)
{
    FILE *f = fopen(file, "re");
    if (!f) {
        if (errno == ENOENT || errno == ESRCH) return -1;
        inspect_failed(error_name(errno));
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t found = -1;
    while (getline(&line, &cap, f) >= 0) {
        if (found < 0) found = 0;
        char perms[5];
        int off = 0;
        if (sscanf(line, "%*s %4s %*s %*s %*s %n", perms, &off) != 1 || line[off] != '/') continue;
        char *name = line + off;
        name[strcspn(name, "\n")] = '\0';
        if (ends_with(name, " (deleted)")) name[strlen(name) - (sizeof " (deleted)" - 1)] = '\0';
        if (emulator && is_content(name)) defer("an emulator has game content mapped");
        if (starts_with_any(name, GAME_ROOTS)) defer("a mapped game file is active in a game installation root");
        if (found || (strcmp(perms, "r-xp") && strcmp(perms, "r--p"))) continue;
        const char *base = strrchr(name, '/') + 1;
        if (ends_with(base, ".so") || strstr(base, ".so.")) continue;
        found = (ssize_t)strlen(name);
        if ((size_t)found >= sizeof image) inspect_failed(error_name(ENAMETOOLONG));
        memcpy(image, name, (size_t)found + 1);
    }
    if (!feof(f)) {
        if (errno != ENOENT && errno != ESRCH) inspect_failed(error_name(errno));
        found = -1;
    }
    free(line);
    fclose(f);
    return found;
}

static ssize_t task_image(const char *pid, int emulator)
{
    if ((size_t)snprintf(path, sizeof path, "%s/maps", pid) >= sizeof path) inspect_failed("OSError");
    ssize_t link = mapped_image(path, emulator);
    if (link > 0) return link;
    if ((size_t)snprintf(path, sizeof path, "%s/task", pid) >= sizeof path) inspect_failed("OSError");
    DIR *dir = opendir(path);
    if (!dir) {
        if (errno == ENOENT || errno == ESRCH) return 0;
        inspect_failed(error_name(errno));
    }
    struct dirent *entry;
    for (errno = 0; (entry = readdir(dir)); errno = 0) {
        const char *tid = entry->d_name;
        if (!*tid || tid[strspn(tid, "0123456789")]) continue;
        if ((size_t)snprintf(path, sizeof path, "%s/task/%s/maps", pid, tid) >= sizeof path)
            inspect_failed("OSError");
        link = mapped_image(path, emulator);
        if (link > 0) break;  /* Live threads share the same mappings. */
    }
    if (!entry && errno && errno != ENOENT && errno != ESRCH) inspect_failed(error_name(errno));
    closedir(dir);
    return link > 0 ? link : 0;
}

static int scan_fds(const char *dir_name)
{
    DIR *dir = opendir(dir_name);
    if (!dir) {
        if (errno == ENOENT || errno == ESRCH) return 0;
        inspect_failed(error_name(errno));
    }
    struct dirent *entry;
    size_t count = 0;
    for (errno = 0; (entry = readdir(dir)); errno = 0) {
        if (entry->d_name[0] == '.') continue;
        if (++count > 2048) defer("emulator descriptor count exceeds the safe limit");
        ssize_t got = readlinkat(dirfd(dir), entry->d_name, image, sizeof image - 1);
        if (got < 0) {
            if (errno == ENOENT || errno == ESRCH) continue;
            inspect_failed(error_name(errno));
        }
        image[got] = '\0';
        if (is_content(image)) defer("an emulator has game content open");
    }
    int err = errno;
    closedir(dir);
    if (err && err != ENOENT && err != ESRCH) inspect_failed(error_name(err));
    return !err && count != 0;
}

static void inspect_fds(const char *pid)
{
    if ((size_t)snprintf(path, sizeof path, "%s/fd", pid) >= sizeof path) inspect_failed("OSError");
    (void)scan_fds(path);
    if ((size_t)snprintf(path, sizeof path, "%s/task", pid) >= sizeof path) inspect_failed("OSError");
    DIR *tasks = opendir(path);
    if (!tasks) CHECK(errno);
    struct dirent *entry;
    for (errno = 0; (entry = readdir(tasks)); errno = 0) {
        const char *tid = entry->d_name;
        if (!*tid || tid[strspn(tid, "0123456789")]) continue;
        if ((size_t)snprintf(path, sizeof path, "%s/task/%s/fd", pid, tid) >= sizeof path)
            inspect_failed("OSError");
        scan_fds(path);
    }
    int err = errno;
    closedir(tasks);
    if (err) CHECK(err);
}

static void inspect(const char *pid)
{
    size_t n, pos, start;
    char *args[8192 + 1];
    size_t argc = 0;

    CHECK(read_limited(pid, "stat", stat_buf, 4096, &n));
    char *tail = stat_buf;
    for (size_t i = 0; i < n; i++)
        if (stat_buf[i] == ')') tail = stat_buf + i + 1;
    const unsigned char *t = (const unsigned char *)tail;
    const size_t tn = n - (size_t)(tail - stat_buf);
    for (pos = 0; pos < tn;) {
        size_t w = py_space(t, tn, pos);
        if (!w) break;
        pos += w;
    }
    if (pos >= tn) inspect_failed("IndexError");
    start = pos;
    while (pos < tn && !py_space(t, tn, pos)) pos++;
    if (pos - start == 1 && t[start] == 'X') return;

    if ((size_t)snprintf(path, sizeof path, "%s/exe", pid) >= sizeof path) inspect_failed("OSError");
    ssize_t link = readlink(path, image, sizeof image - 1);
    const int exe_known = link > 0;
    if (link < 0) {
        if (errno != ENOENT) CHECK(errno);
        link = task_image(pid, 0);
    }
    if (!link && pos - start == 1 && t[start] == 'Z') return;
    image[link] = '\0';
    if (ends_with(image, " (deleted)")) image[link - (ssize_t)(sizeof " (deleted)" - 1)] = '\0';
    if (starts_with_any(image, GAME_ROOTS))
        defer("a native game executable is active in a game installation root");

    CHECK(read_limited(pid, "cmdline", cmd_buf, 16384, &n));
    for (size_t i = 0; i < n;) {           /* split(b'\0'), dropping empty parts */
        size_t j = i;
        while (j < n && cmd_buf[j]) j++;
        if (j > i) args[argc++] = cmd_buf + i;
        i = j + 1;
    }
    args[argc] = NULL;

    CHECK(read_limited(pid, "comm", comm_buf, 256, &n));
    {
        const unsigned char *c = (const unsigned char *)comm_buf;
        size_t a = 0, b = strnlen(comm_buf, n), w;
        while (a < b && (w = py_space(c, b, a))) a += w;
        for (;;) {
            if (b > a && py_space(c, b, b - 1) == 1) b -= 1;
            else if (b >= a + 2 && py_space(c, b, b - 2) == 2) b -= 2;
            else if (b >= a + 3 && py_space(c, b, b - 3) == 3) b -= 3;
            else break;
        }
        memmove(comm_buf, comm_buf + a, b - a);
        comm_buf[b - a] = '\0';
        for (char *p = comm_buf; *p; p++)
            if (*p >= 'A' && *p <= 'Z') *p += 32;
    }
    const char *comm = comm_buf;
    basename_lower(argc ? args[0] : "", executable, sizeof executable);

    basename_lower(image, image_name, sizeof image_name);
    const int helper = starts_with_any(image, HELPER_ROOTS) &&
        (in_list(image_name, HELPERS) || starts_with_any(image_name, HELPER_PREFIXES) ||
         (in_list(image_name, WINE_IMAGES) && in_list(comm, HELPERS)));
    if (exe_known && (in_list(image, ORDINARY_IMAGES) || helper)) return;

    int has_proton = 0, has_run = 0, has_dolphin = 0, wine_exe = 0;
    for (size_t i = 0; i < argc; i++) {
        basename_lower(args[i], name_buf, sizeof name_buf);
        has_proton |= !strcmp(name_buf, "proton");
        has_dolphin |= !strcmp(name_buf, "org.dolphinemu.dolphin-emu");
        wine_exe |= ends_with(name_buf, ".exe") && !in_list(name_buf, HELPERS);
        has_run |= !strcmp(args[i], "run") || !strcmp(args[i], "waitforexitandrun");
    }
    const int wine_runtime = in_list(comm, WINE_IMAGES) || in_list(image_name, WINE_IMAGES);
    if (ends_with(comm, ".exe") || ends_with(executable, ".exe") || (has_proton && has_run) ||
        (wine_runtime && wine_exe))
        defer("a Wine/Proton game or launch is active");

    const int emulator = in_list(comm, EMULATORS) || in_list(executable, EMULATORS) ||
        in_list(image_name, EMULATORS) || !strncmp(executable, "eden-", 5) || has_dolphin;
    if (exe_known || emulator) (void)task_image(pid, emulator);
    if (emulator) {
        int skip = 0;
        for (size_t i = 1; i < argc; i++) {
            if (skip) { skip = 0; continue; }
            if (in_list(args[i], CONFIG_OPTIONS)) { skip = 1; continue; }
            if (!strncmp(args[i], "--exec=", 7) || !strncmp(args[i], "--game=", 7))
                defer("an emulator game session is active");
            if (args[i][0] != '-' && is_content(args[i])) defer("an emulator game session is active");
        }
        /* Also cover games opened from an emulator's library menu. */
        inspect_fds(pid);
    }

    int err = read_limited(pid, "environ", env_buf, 131072, &n);
    if (err || !n) {
        if (err && err != ENOENT && err != ESRCH) inspect_failed(error_name(err));
        if ((size_t)snprintf(path, sizeof path, "%s/task", pid) >= sizeof path) inspect_failed("OSError");
        DIR *tasks = opendir(path);
        if (!tasks) CHECK(errno);
        struct dirent *entry;
        for (errno = 0; (entry = readdir(tasks)); errno = 0) {
            const char *tid = entry->d_name;
            if (!*tid || tid[strspn(tid, "0123456789")]) continue;
            char file[64];
            if ((size_t)snprintf(file, sizeof file, "task/%s/environ", tid) >= sizeof file)
                inspect_failed("OSError");
            err = read_limited(pid, file, env_buf, 131072, &n);
            if (err == ENOENT || err == ESRCH) continue;
            if (err) inspect_failed(error_name(err));
            if (n) break;
        }
        err = errno;
        closedir(tasks);
        if (!entry) {
            if (err) CHECK(err);
            return;
        }
    }
    for (size_t i = 0; i <= n;) {
        size_t j = i;
        while (j < n && env_buf[j]) j++;
        const char *var = env_buf + i, *eq = memchr(var, '=', j - i);
        if (eq && ((eq - var == 10 && !memcmp(var, "SteamAppId", 10)) ||
                   (eq - var == 11 && !memcmp(var, "SteamGameId", 11)))) {
            int digits = eq + 1 < env_buf + j, positive = 0;
            for (const char *p = eq + 1; p < env_buf + j; p++) {
                digits &= *p >= '0' && *p <= '9';
                positive |= *p > '0';
            }
            if (digits && positive) defer("a Steam game session is active");
        }
        i = j + 1;
    }
}

static int check_idle(const char *proc, const char *inhibit)
{
    /* A held advisory lock protects an explicitly requested active session;
     * an old, unlocked lock file does not block updates. */
    int fd;
    do fd = open(inhibit, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC); while (fd < 0 && errno == EINTR);
    if (fd < 0 && errno != ENOENT) inspect_failed(error_name(errno));
    if (fd >= 0) {
        struct stat st;
        int err = fstat(fd, &st) < 0 ? errno : !S_ISREG(st.st_mode) ? EINVAL : 0;
        if (err) {             /* Python's open() refuses directories after fstat */
            close(fd);
            inspect_failed(error_name(err));
        }
        while (flock(fd, LOCK_EX | LOCK_NB) < 0) {
            if (errno == EINTR) continue;
            if (errno == EWOULDBLOCK) defer("a protected session holds the update inhibit lock");
            inspect_failed(error_name(errno));
        }
        close(fd);
    }

    static char pid_dir[PATH_CAP];
    DIR *dir = opendir(proc);
    struct dirent *entry;
    unsigned count = 0;
    if (!dir) inspect_failed(error_name(errno));
    for (errno = 0; (entry = readdir(dir)); errno = 0) {
        const char *p = entry->d_name;
        while (*p >= '0' && *p <= '9') p++;
        if (*p || p == entry->d_name) continue;
        if (++count > 8192) defer("process count exceeds the safe inspection limit");
        if ((size_t)snprintf(pid_dir, sizeof pid_dir, "%s/%s", proc, entry->d_name) >= sizeof pid_dir)
            inspect_failed("OSError");
        inspect(pid_dir);
    }
    if (errno) inspect_failed(error_name(errno));
    closedir(dir);
    puts("Idle: no active game or protected session detected");
    return 0;
}

static __attribute__((noreturn)) void gate_failed(const char *name)
{
    printf("Deferred: gameplay gate unavailable (%s)\n", name);
    exit(75);
}

/* O_CREAT opens an existing inode in place; never unlink/replace a held gate. */
static int init_gate(const char *gate)
{
    struct group *group = getgrnam("claw");
    struct stat st;
    int fd;
    if (!group) gate_failed("KeyError");
    const gid_t gid = group->gr_gid;
    do fd = open(gate, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0660); while (fd < 0 && errno == EINTR);
    if (fd < 0) gate_failed(error_name(errno));
    if (fstat(fd, &st) < 0) gate_failed(error_name(errno));
    if (!S_ISREG(st.st_mode)) gate_failed("OSError");   /* gameplay gate must be a regular file */
    if (fchown(fd, 0, gid) < 0 || fchmod(fd, 0660) < 0) gate_failed(error_name(errno));
    if (close(fd) < 0 && errno != EINTR) gate_failed(error_name(errno));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "--init-gate")) {
        if (argc != 3) {
            fputs("usage: claw-activity-check --init-gate PATH\n", stderr);
            return 1;
        }
        return init_gate(argv[2]);
    }
    if (argc < 3) {
        fputs("usage: claw-activity-check PROC_ROOT INHIBIT_LOCK\n", stderr);
        return 1;
    }
    return check_idle(argv[1], argv[2]);
}
