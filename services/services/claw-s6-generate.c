/* claw-s6-generate: generate the Claw's s6-rc service source from the runit
 * services enabled today.
 *
 * runit stays installed as the fallback init. Each enabled runit service becomes
 * an s6-rc longrun that runs the enabled service's run script from its own
 * directory, so service updates keep applying to both inits. Only scripts that
 * poll runit with `sv check` are replaced by real s6-rc dependencies. runit's
 * stage 1 (/etc/runit/core-services) becomes parallel oneshots, so the desktop
 * session waits only for what it needs instead of the whole sequence.
 *
 * Usage (root, on the Claw): claw-s6-generate SOURCE_DIR
 *
 * C port of claw-s6-generate.py with byte-identical output (contents, modes,
 * directory layout, summary line). Publish a complete sibling tree atomically
 * and retire the old tree through a pinned descriptor. Inputs are only
 * read: /etc/runit/runsvdir/default and /etc/sv (CLAW_S6_GENERATE_RUNIT and
 * CLAW_S6_GENERATE_SV replace them for tests).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SCRIPTS "/etc/claw-s6/oneshot"
#define MAX_SERVICES 512
#define GENERATED_MARKER ".claw-s6-generated"
#define GENERATED_CONTENT "claw-s6-generate\n"

struct oneshot { const char *name, *deps[4], *up, *down; int timeout; };
static const struct oneshot ONESHOTS[] = {
    {"quiet-boot", {NULL}, "quiet-boot.sh", NULL, 2000},
    {"drm-bpc", {"pseudofs", NULL}, "drm-bpc.sh", NULL, 5000},
    {"pseudofs", {NULL}, "pseudofs.sh", NULL, 10000},
    {"modules", {"pseudofs", NULL}, "modules.sh", NULL, 20000},
    {"sysctl", {"pseudofs", NULL}, "sysctl.sh", NULL, 10000},
    {"fsck-rw", {"pseudofs", NULL}, "fsck-rw.sh", NULL, 120000},
    {"swap", {"fsck-rw", NULL}, "swap.sh", NULL, 30000},
    {"udev-early", {"udevd", NULL}, "udev-early.sh", NULL, 20000},
    {"udev-trigger", {"udev-early", NULL}, "udev-trigger.sh", NULL, 20000},
    {"udev-settle", {"udev-trigger", NULL}, "udev-settle.sh", NULL, 60000},
    {"misc", {"fsck-rw", NULL}, "misc.sh", "misc-down.sh", 10000},
    {"cleanup", {"fsck-rw", NULL}, "cleanup.sh", NULL, 10000},
    {"dmesg", {"fsck-rw", NULL}, "dmesg.sh", NULL, 10000},
    {"rc-local", {"fsck-rw", "modules", "udev-trigger", NULL}, "rc-local.sh", NULL, 10000},
    {"boot-complete", {"claw-tty1", NULL}, "boot-complete.sh", NULL, 120000},
};
#define N_ONESHOTS (sizeof ONESHOTS / sizeof *ONESHOTS)

/* Longruns whose run script needs replacing under s6 (runit `sv check` polling or readiness). */
static const struct { const char *name, *run; int notify; } OVERRIDES[] = {
    /* The control socket marks readiness for udev-early; drop the one the initramfs left. */
    {"udevd", "#!/bin/sh\nexec 2>&1\nrm -f /run/udev/control\nexec udevd\n", 0},
    {"dbus", "#!/bin/sh\nexec 2>&1\n[ ! -d /run/dbus ] && install -m755 -g 22 -o 22 -d /run/dbus\n"
             "# The address line on fd 3 tells s6 the bus is ready for its dependants.\n"
             "exec dbus-daemon --system --nofork --nopidfile --print-address=3\n", 3},
    {"NetworkManager", "#!/bin/sh\nexec 2>&1\nexec NetworkManager -n >/dev/null 2>&1\n", 0},
    {"avahi-daemon", "#!/bin/sh\nexec avahi-daemon -s\n", 0},
    {"bluetoothd", "#!/bin/sh\ncd /etc/sv/bluetoothd || exit 1\n[ -r ./conf ] && . ./conf\nexec 2>&1\n"
                   "exec /usr/libexec/bluetooth/bluetoothd -n ${OPTS}\n", 0},
};

/* The session (claw-tty1) needs DRM/input tagged by the real root's udev rules,
 * a writable root, utmp, /tmp/.X11-unix and the system bus - not the full udev
 * settle, the network, the background services or the static-node modules. */
static const struct { const char *name, *deps[7]; } LONGRUN_DEPS[] = {
    {"udevd", {"pseudofs", NULL}},
    {"dbus", {"fsck-rw", NULL}},
    {"NetworkManager", {"dbus", "udev-trigger", NULL}},
    {"avahi-daemon", {"dbus", NULL}},
    {"bluetoothd", {"dbus", "udev-trigger", NULL}},
    {"polkitd", {"dbus", NULL}},
    {"rtkit", {"dbus", NULL}},
    {"chronyd", {"fsck-rw", NULL}},
    {"dhcpcd", {"fsck-rw", "udev-trigger", NULL}},
    {"claw-auto-update", {"fsck-rw", NULL}},
    {"claw-tty1", {"udev-early", "fsck-rw", "misc", "cleanup", "dbus", "drm-bpc", NULL}},
    {"boot-watchdog", {"pseudofs", NULL}},
};
static const char *const DEFAULT_LONGRUN_DEPS[] = {"fsck-rw", "udev-settle", "misc", NULL};
static const char *const GETTY_DEPS[] = {"misc", NULL};

static struct service_input { char name[NAME_MAX + 1], dir[PATH_MAX]; bool finish; } names[MAX_SERVICES];
static const char *longruns[MAX_SERVICES + 1];
static size_t n_longruns;
static int stage_fd = -1;
static char stage[80];
static void discard_stage(void);

static __attribute__((noreturn)) void fail(const char *what, const char *path)
{
    if (errno) fprintf(stderr, "claw-s6-generate: %s %s: %s\n", what, path, strerror(errno));
    else fprintf(stderr, "claw-s6-generate: %s: %s\n", what, path);
    if (stage_fd >= 0) discard_stage();
    exit(1);
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* pathlib.Path.mkdir(mode=0o777, parents=True, exist_ok=...). */
static void make_dirs(char *path, int exist_ok)
{
    if (mkdir(path, 0777) == 0) return;
    if (errno == ENOENT) {
        char *slash = strrchr(path, '/');
        if (!slash || slash == path) fail("mkdir", path);
        *slash = '\0';
        make_dirs(path, 1);
        *slash = '/';
        if (mkdir(path, 0777) == 0) return;
        if (errno == ENOENT) fail("mkdir", path);
    }
    if (!exist_ok || !is_dir(path)) fail("mkdir", path);
}

static int output_dir(int parent, const char *name)
{
    if (mkdirat(parent, name, 0777) < 0) fail("mkdirat", name);
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) fail("openat", name);
    return fd;
}

static void write_file(int parent, const char *path, const char *text, mode_t mode)
{
    size_t len = strlen(text), done = 0;
    int fd;
    do fd = openat(parent, path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    while (fd < 0 && errno == EINTR);
    if (fd < 0) fail("open", path);
    while (done < len) {
        ssize_t put = write(fd, text + done, len - done);
        if (put < 0 && errno == EINTR) continue;
        if (put < 0) fail("write", path);
        done += (size_t)put;
    }
    if (fchmod(fd, mode) < 0) fail("fchmod", path);
    if (close(fd) < 0 && errno != EINTR) fail("close", path);
}


static int is_service(const char *name)
{
    for (size_t i = 0; i < N_ONESHOTS; i++)
        if (!strcmp(ONESHOTS[i].name, name)) return 1;
    for (size_t i = 0; i < n_longruns; i++)
        if (!strcmp(longruns[i], name)) return 1;
    return 0;
}

static void dependencies(int service, const char *const *deps)
{
    int dir = output_dir(service, "dependencies.d");
    for (; *deps; deps++)
        if (is_service(*deps)) write_file(dir, *deps, "", 0644);
    close(dir);
}

/* shutil.rmtree's fd-based walk: never follows symlinks below the top directory. */
struct mount_info { uint64_t id; unsigned int major, minor; unsigned int mask; uint64_t attrs; };

static bool mount_info_fd(int fd, struct mount_info *m)
{
    struct statx sx;
    memset(&sx, 0, sizeof sx);
    if (statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS | STATX_MNT_ID, &sx) < 0) {
        if (errno == ENOSYS) return false;
        fail("statx", "service tree");
    }
    m->mask = sx.stx_mask;
    m->id = sx.stx_mnt_id;
    m->major = sx.stx_dev_major;
    m->minor = sx.stx_dev_minor;
    m->attrs = sx.stx_attributes;
    return true;
}

static void verify_entry(int parent, const char *name, int fd)
{
    struct stat expected, actual;
    if (fstat(fd, &expected) < 0 || fstatat(parent, name, &actual, AT_SYMLINK_NOFOLLOW) < 0)
        fail("stat", name);
    if (expected.st_dev != actual.st_dev || expected.st_ino != actual.st_ino) {
        errno = ESTALE;
        fail("directory changed", name);
    }
}

static bool has_generated_marker(int fd)
{
    int marker = openat(fd, GENERATED_MARKER, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (marker < 0) return false;
    struct stat st;
    char buf[sizeof GENERATED_CONTENT];
    bool valid = fstat(marker, &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_size == sizeof buf - 1 && read(marker, buf, sizeof buf) == sizeof buf - 1 &&
                 !memcmp(buf, GENERATED_CONTENT, sizeof buf - 1);
    close(marker);
    return valid;
}

/* Verify the entire tree first, then repeat the checks during removal. */
static void walk_contents(int dir_fd, dev_t root_dev, const struct mount_info *root_mount,
                          const char *shown, int depth, bool remove_entries)
{
    char batch[16][NAME_MAX + 1];
    if (depth > 128) { errno = ELOOP; fail("rmtree", shown); }
    int copy = dup(dir_fd);
    DIR *dir = copy < 0 ? NULL : fdopendir(copy);
    if (!dir) fail("scandir", shown);
    rewinddir(dir);
    bool check_generated = !remove_entries && depth == 0;
    for (;;) {
        struct dirent *entry;
        size_t count = 0;
        for (errno = 0; count < 16 && (entry = readdir(dir)); errno = 0)
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                strcpy(batch[count++], entry->d_name);
        if (errno) fail("scandir", shown);
        if (!count) break;
        if (check_generated) {
            if (!has_generated_marker(dir_fd)) {
                errno = EINVAL;
                fail("refusing to replace unrelated SOURCE_DIR", shown);
            }
            check_generated = false;
        }
        for (size_t i = 0; i < count; i++) {
            struct stat before, after;
            if (fstatat(dir_fd, batch[i], &before, AT_SYMLINK_NOFOLLOW) < 0) fail("lstat", batch[i]);
            bool directory = S_ISDIR(before.st_mode);
            int flags = directory ? O_RDONLY | O_NONBLOCK | O_DIRECTORY : O_PATH;
            int sub = openat(dir_fd, batch[i], flags | O_CLOEXEC | O_NOFOLLOW);
            if (sub < 0) fail("open", batch[i]);
            if (fstat(sub, &after) < 0) fail("fstat", batch[i]);
            struct mount_info child_mount;
            bool have_mount = mount_info_fd(sub, &child_mount);
            bool mounted = have_mount && (root_mount->mask & STATX_MNT_ID) && (child_mount.mask & STATX_MNT_ID)
                ? child_mount.id != root_mount->id || child_mount.major != root_mount->major || child_mount.minor != root_mount->minor
                : (have_mount && (child_mount.attrs & STATX_ATTR_MOUNT_ROOT)) || after.st_dev != root_dev;
            if (mounted) {
                close(sub);
                errno = EXDEV;
                fail("refusing to cross filesystem", batch[i]);
            }
            if (before.st_dev != after.st_dev || before.st_ino != after.st_ino) {
                errno = 0;
                fail("Cannot call rmtree on a symbolic link", batch[i]);
            }
            if (directory) {
                struct stat parent_before, parent_after;
                if (fstat(dir_fd, &parent_before) < 0) fail("fstat", batch[i]);
                verify_entry(sub, "..", dir_fd);
                if (after.st_uid != geteuid()) {
                    close(sub); errno = EPERM; fail("unsafe directory owner", batch[i]);
                }
                walk_contents(sub, root_dev, root_mount, batch[i], depth + 1, remove_entries);
                if (remove_entries && (fstatat(sub, "..", &parent_after, AT_SYMLINK_NOFOLLOW) < 0 ||
                    parent_before.st_dev != parent_after.st_dev || parent_before.st_ino != parent_after.st_ino)) {
                    close(sub); errno = ESTALE; fail("directory changed", batch[i]);
                }
            }
            if (remove_entries) {
                if (directory) {
                    verify_entry(dir_fd, batch[i], sub);
                    struct stat parent_now, parent_check;
                    if (fstat(dir_fd, &parent_now) < 0 || fstatat(sub, "..", &parent_check, 0) < 0 ||
                        parent_now.st_dev != parent_check.st_dev || parent_now.st_ino != parent_check.st_ino) {
                        errno = ESTALE; fail("directory changed", batch[i]);
                    }
                }
                if (unlinkat(dir_fd, batch[i], directory ? AT_REMOVEDIR : 0) < 0)
                    fail(directory ? "rmdir" : "unlink", batch[i]);
            }
            close(sub);
        }
        if (remove_entries) rewinddir(dir);
    }
    closedir(dir);
}

static void discard_stage(void)
{
    int fd = stage_fd;
    stage_fd = -1;
    struct stat st;
    struct mount_info mount = {0};
    verify_entry(AT_FDCWD, stage, fd);
    if (fstat(fd, &st) < 0) fail("fstat", stage);
    mount_info_fd(fd, &mount);
    walk_contents(fd, st.st_dev, &mount, stage, 0, true);
    if (rmdir(stage) < 0) fail("rmdir", stage);
    close(fd);
}

/* Walk the actual input directory back to the filesystem root. */
static void protect_tree(const struct stat *source, int fd, const char *path)
{
    if (!source) { close(fd); return; }
    struct stat here, parent;
    if (fd < 0 || fstat(fd, &here) < 0) fail("fstat", path);
    for (;;) {
        if (source->st_dev == here.st_dev && source->st_ino == here.st_ino) {
            errno = EINVAL;
            fail("unsafe SOURCE_DIR", path);
        }
        int up = openat(fd, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (up < 0 || fstat(up, &parent) < 0) fail("open parent", path);
        close(fd);
        if (parent.st_dev == here.st_dev && parent.st_ino == here.st_ino) {
            close(up);
            return;
        }
        fd = up;
        here = parent;
    }
}

/* pathlib normalisation: collapse '//' and '/./', drop a trailing slash. */
static void normalise(const char *in, char *out)
{
    size_t n = 0;
    if (*in == '/') out[n++] = '/';
    while (*in) {
        while (*in == '/') in++;
        const char *end = strchrnul(in, '/');
        const size_t len = (size_t)(end - in);
        if (len == 2 && !memcmp(in, "..", 2)) { errno = EINVAL; fail("unsafe SOURCE_DIR", in); }
        if (len && !(len == 1 && *in == '.')) {
            if (n + len + 2 >= PATH_MAX) { errno = ENAMETOOLONG; fail("path", in); }
            if (n && out[n - 1] != '/') out[n++] = '/';
            memcpy(out + n, in, len);
            n += len;
        }
        in = end;
    }
    if (!n) out[n++] = '.';
    out[n] = '\0';
}

/* Resolve the existing prefix even when make_dirs will create several components. */
static void resolve_dir(const char *path, char *out)
{
    if (realpath(path, out)) return;
    if (errno != ENOENT) fail("realpath", path);
    char prefix[PATH_MAX];
    normalise(path, prefix);
    size_t end = strlen(prefix);
    while (!realpath(prefix, out)) {
        if (errno != ENOENT) fail("realpath", path);
        struct stat st;
        if (lstat(prefix, &st) == 0) { errno = ELOOP; fail("unresolved link", path); }
        char *slash = strrchr(prefix, '/');
        if (!slash || slash == prefix) {
            if (!realpath(slash ? "/" : ".", out)) fail("realpath", path);
            end = slash ? 1 : 0;
            break;
        }
        end = (size_t)(slash - prefix);
        *slash = 0;
    }
    normalise(path, prefix);
    const char *suffix = prefix + end;
    if (*suffix == '/') suffix++;
    if (*suffix) {
        size_t len = strlen(out);
        if (len + strlen(suffix) + 2 > PATH_MAX) { errno = ENAMETOOLONG; fail("path", path); }
        if (len > 1) out[len++] = '/';
        strcpy(out + len, suffix);
    }
}

static int contains_dir(const char *parent, const char *path)
{
    size_t len = strlen(parent);
    return !strcmp(parent, "/") || (!strncmp(parent, path, len) && (!path[len] || path[len] == '/'));
}

/* Expand one component at a time so a link back out cannot hide a visit to SOURCE_DIR. */
static void check_hops(const char *source, const char *base, const char *name)
{
    char path[PATH_MAX], pending[PATH_MAX], link[PATH_MAX];
    if ((size_t)snprintf(pending, sizeof pending, "%s/%s", base, name) >= sizeof pending) {
        errno = ENAMETOOLONG;
        fail("path", name);
    }
    if (!realpath(pending[0] == '/' ? "/" : ".", path)) fail("realpath", base);
    unsigned hops = 0;
    for (char *p = pending; *p;) {
        if (*p == '/') { p++; continue; }
        char *end = strchrnul(p, '/');
        size_t len = (size_t)(end - p), prefix = strlen(path);
        if (len == 2 && !memcmp(p, "..", 2)) {
            char *slash = strrchr(path, '/');
            if (slash != path) *slash = 0;
            else path[1] = 0;
        } else if (len != 1 || *p != '.') {
            size_t off = prefix + (prefix > 1);
            if (off + len >= sizeof path) { errno = ENAMETOOLONG; fail("path", name); }
            if (prefix > 1) path[prefix] = '/';
            memcpy(path + off, p, len);
            path[off + len] = 0;
        }
        if (contains_dir(source, path)) { errno = EINVAL; fail("SOURCE_DIR overlaps runit input", path); }
        ssize_t n = readlink(path, link, sizeof link);
        if (n < 0) {
            if (errno == ENOENT) return;
            if (errno != EINVAL) fail("readlink", path);
            p = end;
            continue;
        }
        if (++hops > 40) { errno = ELOOP; fail("readlink", path); }
        size_t rest = strlen(end) + 1;
        if ((size_t)n + rest > sizeof pending) { errno = ENAMETOOLONG; fail("readlink", path); }
        memmove(pending + n, end, rest);
        memcpy(pending, link, (size_t)n);
        path[link[0] == '/' ? 1 : prefix] = 0;
        p = pending;
    }
}

static void check_service(const char *source, const char *base, int fd, const char *name, struct service_input *input)
{
    check_hops(source, base, name);
    char directory[PATH_MAX];
    const char *const paths[] = {"", "/run", "/finish"};
    for (size_t i = 0; i < sizeof paths / sizeof *paths; i++) {
        char path[64], target[PATH_MAX];
        if (i) check_hops(source, directory, paths[i] + 1);
        snprintf(path, sizeof path, "/proc/self/fd/%d%s", fd, paths[i]);
        if (!realpath(path, target)) {
            if (i && errno == ENOENT) continue;
            fail("realpath", name);
        }
        if (contains_dir(source, target)) {
            errno = EINVAL;
            fail("SOURCE_DIR overlaps runit input", target);
        }
        if (i == 0) strcpy(directory, target);
        if (input && i == 0) strcpy(input->dir, target);
        if (input && i == 2) input->finish = true;
    }
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const struct service_input *)a)->name, ((const struct service_input *)b)->name);
}

static void quote_name(char *out, const char *name)
{
    *out++ = '\'';
    for (; *name; name++) {
        if (*name == '\'') { memcpy(out, "'\\''", 4); out += 4; }
        else *out++ = *name;
    }
    *out++ = '\'';
    *out = 0;
}

int main(int argc, char **argv)
{
    const char *runit = getenv("CLAW_S6_GENERATE_RUNIT"), *sv = getenv("CLAW_S6_GENERATE_SV");
    char source[PATH_MAX], folder[PATH_MAX], file[PATH_MAX], text[PATH_MAX * 2], resolved[PATH_MAX];
    struct stat st;
    size_t n_enabled = 0;

    if (argc != 2 || geteuid() != 0) {
        fputs("usage (root): claw-s6-generate.py SOURCE_DIR\n", stderr);
        return 1;
    }
    runit = runit ? runit : "/etc/runit/runsvdir/default";  /* /var/service exists only under runit */
    sv = sv ? sv : "/etc/sv";
    normalise(argv[1], source);
    if (!strcmp(source, "/") || !strcmp(source, ".")) {
        errno = EINVAL;
        fail("unsafe SOURCE_DIR", argv[1]);
    }
    DIR *dir = opendir(runit);
    if (!dir) fail("scandir", runit);
    resolve_dir(source, resolved);
    if (!realpath(runit, folder)) fail("realpath", runit);
    resolve_dir(sv, file);
    if (contains_dir(resolved, folder) || contains_dir(folder, resolved) ||
        contains_dir(resolved, file) || contains_dir(file, resolved)) {
        errno = EINVAL;
        fail("SOURCE_DIR overlaps runit input", source);
    }
    const char *slash = strrchr(source, '/');
    const char *base = slash ? slash + 1 : source;
    if (slash && slash != source) {
        size_t len = (size_t)(slash - source);
        memcpy(folder, source, len);
        folder[len] = 0;
        make_dirs(folder, 1);
    } else strcpy(folder, slash ? "/" : ".");
    int parent = open(folder, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) fail("open", folder);
    int old = openat(parent, base, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat dest;
    if (old < 0 && errno != ENOENT) fail("open", source);
    if (old >= 0 && fstat(old, &dest) < 0) fail("fstat", source);
    const struct stat *existing = old >= 0 ? &dest : NULL;
    protect_tree(existing, open("/", O_PATH | O_DIRECTORY | O_CLOEXEC), "/");
    protect_tree(existing, open(".", O_PATH | O_DIRECTORY | O_CLOEXEC), ".");
    protect_tree(existing, dup(dirfd(dir)), runit);
    int svfd = open(sv, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (svfd >= 0) protect_tree(existing, dup(svfd), sv);
    else if (errno != ENOENT) fail("open", sv);

    struct dirent *entry;
    for (errno = 0; (entry = readdir(dir)); errno = 0) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        int service = openat(dirfd(dir), entry->d_name, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (service < 0) {
            if (errno == ENOENT || errno == ENOTDIR) continue;
            fail("open", entry->d_name);
        }
        int enabled = fstatat(service, "run", &st, 0) == 0;
        struct service_input item = {0};
        if (enabled) check_service(resolved, runit, service, entry->d_name, &item);
        protect_tree(existing, service, entry->d_name);
        if (!enabled) continue;
        if (svfd >= 0) {
            int input = openat(svfd, entry->d_name, O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (input >= 0) {
                check_service(resolved, sv, input, entry->d_name, NULL);
                protect_tree(existing, input, entry->d_name);
            } else if (errno != ENOENT && errno != ENOTDIR) fail("open", entry->d_name);
        }
        if (is_service(entry->d_name) || !strcmp(entry->d_name, "default") ||
            !strcmp(entry->d_name, "boot-watchdog")) {
            fprintf(stderr, "claw-s6-generate: skipping reserved runit name: %s\n", entry->d_name);
            continue;
        }
        if (n_enabled == MAX_SERVICES) { errno = EOVERFLOW; fail("too many services in", runit); }
        strcpy(item.name, entry->d_name);
        names[n_enabled++] = item;
    }
    if (errno) fail("scandir", runit);
    closedir(dir);
    snprintf(stage, sizeof stage, "/proc/self/fd/%d/.claw-s6-XXXXXX", parent);
    if (!mkdtemp(stage)) fail("mkdtemp", stage);
    int dfd = open(stage, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) { rmdir(stage); fail("open", stage); }
    stage_fd = dfd;
    qsort(names, n_enabled, sizeof *names, by_name);
    for (size_t i = 0; i < n_enabled; i++) longruns[n_longruns++] = names[i].name;
    longruns[n_longruns++] = "boot-watchdog";

    for (size_t i = 0; i < N_ONESHOTS; i++) {
        const struct oneshot *o = &ONESHOTS[i];
        int service = output_dir(dfd, o->name);
        write_file(service, "type", "oneshot\n", 0644);
        snprintf(text, sizeof text, "/bin/sh " SCRIPTS "/%s\n", o->up);
        write_file(service, "up", text, 0644);
        if (o->down) {
            snprintf(text, sizeof text, "/bin/sh " SCRIPTS "/%s\n", o->down);
            write_file(service, "down", text, 0644);
        }
        snprintf(text, sizeof text, "%d\n", o->timeout);
        write_file(service, "timeout-up", text, 0644);
        dependencies(service, o->deps);
        close(service);
    }

    for (size_t i = 0; i < n_longruns; i++) {
        const char *name = longruns[i];
        const char *const *deps = DEFAULT_LONGRUN_DEPS;
        size_t k;
        int service = output_dir(dfd, name);
        write_file(service, "type", "longrun\n", 0644);
        for (k = 0; k < sizeof OVERRIDES / sizeof *OVERRIDES && strcmp(OVERRIDES[k].name, name); k++) {}
        if (!strcmp(name, "boot-watchdog")) {
            write_file(service, "run", "#!/bin/sh\nexec /bin/sh " SCRIPTS "/boot-watchdog.sh\n", 0755);
        } else if (k < sizeof OVERRIDES / sizeof *OVERRIDES) {
            write_file(service, "run", OVERRIDES[k].run, 0755);
            if (OVERRIDES[k].notify) {
                snprintf(text, sizeof text, "%d\n", OVERRIDES[k].notify);
                write_file(service, "notification-fd", text, 0644);
            }
        } else {
            /* Run the unchanged runit script from its own directory (conf, ${PWD##*-}). */
            char quoted[4 * PATH_MAX + 3], script[8 * PATH_MAX + 128];
            quote_name(quoted, names[i].dir);
            int prefix = (int)strlen(quoted) - 1; /* append the script name inside the quotes */
            snprintf(script, sizeof script, "#!/bin/sh\ncd %s || exit 1\nexec %.*s/run'\n", quoted, prefix, quoted);
            write_file(service, "run", script, 0755);
            if (names[i].finish) {
                snprintf(script, sizeof script, "#!/bin/sh\ncd %s || exit 0\nexec %.*s/finish' \"$@\"\n",
                         quoted, prefix, quoted);
                write_file(service, "finish", script, 0755);
            }
        }
        if (!strncmp(name, "agetty-", 7)) {
            deps = GETTY_DEPS;
        } else {
            for (k = 0; k < sizeof LONGRUN_DEPS / sizeof *LONGRUN_DEPS; k++)
                if (!strcmp(LONGRUN_DEPS[k].name, name)) { deps = LONGRUN_DEPS[k].deps; break; }
        }
        dependencies(service, deps);
        close(service);
    }

    if (svfd >= 0) close(svfd);
    int bundle = output_dir(dfd, "default");
    write_file(bundle, "type", "bundle\n", 0644);
    int contents = output_dir(bundle, "contents.d");
    for (size_t i = 0; i < N_ONESHOTS + n_longruns; i++)
        write_file(contents, i < N_ONESHOTS ? ONESHOTS[i].name : longruns[i - N_ONESHOTS], "", 0644);
    close(contents);
    close(bundle);
    write_file(dfd, GENERATED_MARKER, GENERATED_CONTENT, 0644);
    struct mount_info root_mount = {0};
    if (existing) {
        if (dest.st_uid != geteuid()) { errno = EPERM; fail("unsafe directory owner", source); }
        mount_info_fd(old, &root_mount);
        walk_contents(old, dest.st_dev, &root_mount, source, 0, false);
        verify_entry(parent, base, old);
    }
    verify_entry(AT_FDCWD, stage, dfd);
    if (fchmod(dfd, 0755) < 0) fail("fchmod", stage);
    if (renameat2(AT_FDCWD, stage, parent, base, existing ? RENAME_EXCHANGE : RENAME_NOREPLACE) < 0)
        fail("renameat2", source);
    stage_fd = -1;
    close(dfd);
    if (existing) {
        verify_entry(AT_FDCWD, stage, old);
        verify_entry(old, "..", parent);
        if (fchmod(old, 0700) < 0) fail("fchmod", stage);
        char graveyard[64];
        snprintf(graveyard, sizeof graveyard, "/proc/self/fd/%d/.claw-s6-graveyard.XXXXXX", parent);
        if (!mkdtemp(graveyard)) fail("mkdtemp", graveyard);
        int grave_fd = open(graveyard, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat grave_st;
        if (grave_fd < 0 || fstat(grave_fd, &grave_st) < 0 || grave_st.st_uid != geteuid() ||
            (grave_st.st_mode & 07777) != 0700) { errno = EPERM; fail("unsafe graveyard", graveyard); }
        if (renameat(AT_FDCWD, stage, grave_fd, "retired") < 0) fail("rename retired", stage);
        verify_entry(grave_fd, "retired", old);
        if (fchmod(old, 0700) < 0) fail("fchmod", stage);
        walk_contents(old, dest.st_dev, &root_mount, stage, 0, true);
        verify_entry(grave_fd, "retired", old);
        if (unlinkat(grave_fd, "retired", AT_REMOVEDIR) < 0) fail("rmdir", stage);
        close(grave_fd);
        if (unlinkat(parent, strrchr(graveyard, '/') + 1, AT_REMOVEDIR) < 0) fail("rmdir", graveyard);
        close(old);
    }
    close(parent);
    printf("%zu oneshots, %zu longruns: ", N_ONESHOTS, n_longruns);
    for (size_t i = 0; i < n_longruns; i++) printf(i ? ", %s" : "%s", longruns[i]);
    putchar('\n');
    return 0;
}
