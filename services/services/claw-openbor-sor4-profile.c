/*
 * claw-openbor-sor4-profile - give every installed OpenBOR module the
 * Streets of Rage 4 style player-one layout on the handheld's pad.
 *
 * C17 rewrite of the Python claw-openbor-sor4-profile.  Like the original it
 * takes no arguments (they are ignored), walks
 * $CLAW_HOME/.local/share/openbor/<game>/Saves/<name>.cfg in sorted order
 * (CLAW_HOME defaults to /home/claw), resets malformed profiles to the
 * engine defaults and rewrites the four 13-word key tables (little-endian
 * uint32) of known modules.  Every rewrite goes through <file>.cfg.next,
 * keeps the file mode, is fsynced and then renamed over the profile.
 * Errors end the run with the Python exception text and status 1.
 *
 * Build: gcc -O2 -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
 *            -o claw-openbor-sor4-profile claw-openbor-sor4-profile.c
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define OPENBOR_DEFAULT_HOME "/home/claw"
#define OPENBOR_FLOAT_ONE 0x3F800000u /* struct.unpack("<I", struct.pack("<f", 1.0)) */
#define OPENBOR_FN static __attribute__((unused))

static __attribute__((unused)) const char *const openbor_legacy_games[] = {"legend-double-dragon", "marvel-first-alliance-2",
                                                   "rise-of-warduke", NULL};
static __attribute__((unused)) const char *const openbor_mid_games[] = {"final-fight-lns-ultimate", "streets-of-rage-xxx", NULL};
static __attribute__((unused)) const char *const openbor_modern_games[] = {NULL};
static const uint32_t openbor_player_one[13] = {624, 626, 627, 625, 601, 603, 604, 605, 602, 606, 608, 69, 0};
static const uint32_t openbor_final_fight_player_one[13] = {624, 626, 627, 625, 601, 603, 604,
                                                            602, 605, 606, 608, 69,  0};

OPENBOR_FN bool openbor_in(const char *const *set, const char *game)
{
    for (size_t i = 0; set[i]; i++)
        if (!strcmp(set[i], game))
            return true;
    return false;
}

OPENBOR_FN const uint32_t *openbor_controls_for(const char *game)
{
    return strcmp(game, "final-fight-lns-ultimate") ? openbor_player_one : openbor_final_fight_player_one;
}

/* ------------------------------------------------------------------------ */
/* Python-compatible failure output                                         */
/* ------------------------------------------------------------------------ */

OPENBOR_FN const char *openbor_errno_type(int e)
{
    switch (e) {
    case ENOENT:
        return "FileNotFoundError";
    case EEXIST:
        return "FileExistsError";
    case EISDIR:
        return "IsADirectoryError";
    case ENOTDIR:
        return "NotADirectoryError";
    case EACCES:
    case EPERM:
        return "PermissionError";
    case EINTR:
        return "InterruptedError";
    case EAGAIN:
        return "BlockingIOError";
    default:
        return "OSError";
    }
}

OPENBOR_FN void openbor_repr(const char *s)
{
    bool sq = strchr(s, '\'') != NULL, dq = strchr(s, '"') != NULL;
    char q = (sq && !dq) ? '"' : '\'';
    fputc(q, stderr);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == (unsigned char)q || *p == '\\')
            fprintf(stderr, "\\%c", *p);
        else if (*p == '\n')
            fputs("\\n", stderr);
        else if (*p == '\t')
            fputs("\\t", stderr);
        else if (*p == '\r')
            fputs("\\r", stderr);
        else if (*p < 0x20 || *p == 0x7F)
            fprintf(stderr, "\\x%02x", *p);
        else
            fputc(*p, stderr);
    }
    fputc(q, stderr);
}

/* Prints "<Type>: [Errno N] <text>: 'a'[ -> 'b']" and exits with status 1. */
OPENBOR_FN _Noreturn void openbor_fail(int e, const char *path, const char *path2)
{
    fprintf(stderr, "%s: [Errno %d] %s", openbor_errno_type(e), e, strerror(e));
    if (path) {
        fputs(": ", stderr);
        openbor_repr(path);
        if (path2) {
            fputs(" -> ", stderr);
            openbor_repr(path2);
        }
    }
    fputc('\n', stderr);
    exit(1);
}

OPENBOR_FN _Noreturn void openbor_oom(void)
{
    fputs("MemoryError\n", stderr);
    exit(1);
}

OPENBOR_FN void *openbor_alloc(void *old, size_t n)
{
    void *p = realloc(old, n ? n : 1);
    if (!p)
        openbor_oom();
    return p;
}

OPENBOR_FN char *openbor_join(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    bool slash = la && a[la - 1] == '/';
    char *p = openbor_alloc(NULL, la + lb + 2);
    memcpy(p, a, la);
    if (!slash)
        p[la++] = '/';
    memcpy(p + la, b, lb + 1);
    return p;
}

/* ------------------------------------------------------------------------ */
/* Profile layouts                                                          */
/* ------------------------------------------------------------------------ */

OPENBOR_FN void openbor_put(uint8_t *raw, size_t word, uint32_t value)
{
    raw[word * 4] = (uint8_t)value;
    raw[word * 4 + 1] = (uint8_t)(value >> 8);
    raw[word * 4 + 2] = (uint8_t)(value >> 16);
    raw[word * 4 + 3] = (uint8_t)(value >> 24);
}

OPENBOR_FN uint32_t openbor_get(const uint8_t *raw, size_t word)
{
    return (uint32_t)raw[word * 4] | (uint32_t)raw[word * 4 + 1] << 8 | (uint32_t)raw[word * 4 + 2] << 16 |
           (uint32_t)raw[word * 4 + 3] << 24;
}

typedef struct {
    uint32_t words[96];
    size_t n;
} openbor_words;

OPENBOR_FN void openbor_push(openbor_words *w, const uint32_t *values, size_t n)
{
    for (size_t i = 0; i < n; i++)
        w->words[w->n++] = values[i];
}

OPENBOR_FN void openbor_push_ports(openbor_words *w, const uint32_t *player, uint32_t stride)
{
    for (uint32_t port = 0; port < 4; port++)
        for (size_t i = 0; i < 13; i++)
            w->words[w->n++] = player[i] ? player[i] + stride * port : 0;
}

OPENBOR_FN uint8_t *openbor_pack(const openbor_words *w, size_t *len)
{
    uint8_t *raw = openbor_alloc(NULL, w->n * 4);
    for (size_t i = 0; i < w->n; i++)
        openbor_put(raw, i, w->words[i]);
    *len = w->n * 4;
    return raw;
}

OPENBOR_FN uint8_t *openbor_legacy_default(size_t *len)
{
    static const uint32_t head[] = {0x00033747, 0, 0, 1, 44100, 15, 1, 100, 120, 16, 1, 0, 0};
    static const uint32_t tail[] = {0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, 1, OPENBOR_FLOAT_ONE, 0, 0};
    openbor_words w = {.n = 0};
    openbor_push(&w, head, 13);
    openbor_push_ports(&w, openbor_player_one, 32);
    openbor_push(&w, tail, sizeof tail / sizeof tail[0]);
    return openbor_pack(&w, len); /* 85 words */
}

OPENBOR_FN uint8_t *openbor_mid_default(const char *game, size_t *len)
{
    static const uint32_t head[] = {0x00033748, 0, 0, 1, 44100, 15, 1, 100, 120, 16, 1, 0, 0};
    static const uint32_t tail[] = {0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 1, OPENBOR_FLOAT_ONE, 1};
    openbor_words w = {.n = 0};
    openbor_push(&w, head, 13);
    openbor_push_ports(&w, openbor_controls_for(game), 64);
    openbor_push(&w, tail, sizeof tail / sizeof tail[0]);
    return openbor_pack(&w, len); /* 87 words */
}

OPENBOR_FN uint8_t *openbor_modern_default(size_t *len)
{
    static const uint32_t head[] = {0x00033749, 0, 0, 100, 1, 100, 100, 1, 0, 0};
    static const uint32_t tail[] = {0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0, 0, 1, 1, OPENBOR_FLOAT_ONE, 1};
    openbor_words w = {.n = 0};
    openbor_push(&w, head, 10);
    openbor_push_ports(&w, openbor_player_one, 64);
    openbor_push(&w, tail, sizeof tail / sizeof tail[0]);
    return openbor_pack(&w, len); /* 80 words */
}

OPENBOR_FN void openbor_apply(uint8_t *raw, size_t start, uint32_t stride, const uint32_t *player)
{
    for (uint32_t port = 0; port < 4; port++)
        for (size_t i = 0; i < 13; i++)
            openbor_put(raw, start + port * 13 + i, player[i] ? player[i] + stride * port : 0);
}

/* ------------------------------------------------------------------------ */
/* Files                                                                    */
/* ------------------------------------------------------------------------ */

OPENBOR_FN uint8_t *openbor_read(const char *path, size_t *len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        openbor_fail(errno, path, NULL);
    uint8_t *data = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : 4096;
            data = openbor_alloc(data, cap);
        }
        ssize_t r = read(fd, data + n, cap - n);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            openbor_fail(errno, path, NULL);
        }
        if (!r)
            break;
        n += (size_t)r;
    }
    close(fd);
    *len = n;
    return data;
}

/* replace(): write <name>.next, copy the mode, fsync, rename over. */
OPENBOR_FN void openbor_replace(const char *path, const uint8_t *raw, size_t len)
{
    size_t pl = strlen(path);
    char *candidate = openbor_alloc(NULL, pl + 6);
    memcpy(candidate, path, pl);
    memcpy(candidate + pl, ".next", 6);
    int fd = open(candidate, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0)
        openbor_fail(errno, candidate, NULL);
    for (size_t off = 0; off < len;) {
        ssize_t w = write(fd, raw + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            openbor_fail(errno, NULL, NULL);
        }
        off += (size_t)w;
    }
    if (fsync(fd) || close(fd))
        openbor_fail(errno, NULL, NULL);
    struct stat st;
    if (stat(path, &st))
        openbor_fail(errno, path, NULL);
    if (chmod(candidate, st.st_mode & 07777))
        openbor_fail(errno, candidate, NULL);
    if (rename(candidate, path))
        openbor_fail(errno, candidate, path);
    free(candidate);
}

/* ------------------------------------------------------------------------ */
/* ROOT.glob("<game>/Saves/<name>.cfg") in sorted (per-component) order    */
/* ------------------------------------------------------------------------ */

typedef struct {
    char *game, *name, *path;
} openbor_config;

OPENBOR_FN int openbor_compare(const void *a, const void *b)
{
    const openbor_config *x = a, *y = b;
    int c = strcmp(x->game, y->game);
    return c ? c : strcmp(x->name, y->name);
}

OPENBOR_FN bool openbor_is_dir(const char *dir, const struct dirent *entry)
{
    if (entry->d_type == DT_DIR)
        return true;
    if (entry->d_type != DT_LNK && entry->d_type != DT_UNKNOWN)
        return false;
    char *full = openbor_join(dir, entry->d_name);
    struct stat st;
    bool is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
    free(full);
    return is_dir;
}

OPENBOR_FN openbor_config *openbor_glob(const char *root, size_t *count)
{
    openbor_config *items = NULL;
    size_t n = 0;
    DIR *games = opendir(root);
    if (!games) {
        *count = 0;
        return NULL;
    }
    struct dirent *g;
    while ((g = readdir(games))) {
        if (!strcmp(g->d_name, ".") || !strcmp(g->d_name, ".."))
            continue;
        if (!openbor_is_dir(root, g))
            continue;
        char *game_dir = openbor_join(root, g->d_name);
        char *saves = openbor_join(game_dir, "Saves");
        free(game_dir);
        DIR *dir = opendir(saves);
        if (dir) {
            struct dirent *e;
            while ((e = readdir(dir))) {
                size_t len = strlen(e->d_name);
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                    continue;
                if (len < 4 || strcmp(e->d_name + len - 4, ".cfg"))
                    continue;
                items = openbor_alloc(items, (n + 1) * sizeof *items);
                items[n].game = strdup(g->d_name);
                items[n].name = strdup(e->d_name);
                items[n].path = openbor_join(saves, e->d_name);
                if (!items[n].game || !items[n].name)
                    openbor_oom();
                n++;
            }
            closedir(dir);
        }
        free(saves);
    }
    closedir(games);
    qsort(items, n, sizeof *items, openbor_compare);
    *count = n;
    return items;
}

#ifndef CLAW_OPENBOR_NO_MAIN
int main(void)
{
    const char *home = getenv("CLAW_HOME");
    char *root = openbor_join(home && *home ? home : OPENBOR_DEFAULT_HOME, ".local/share/openbor");
    size_t count;
    openbor_config *configs = openbor_glob(root, &count);
    for (size_t i = 0; i < count; i++) {
        const char *game = configs[i].game;
        size_t len;
        uint8_t *raw = openbor_read(configs[i].path, &len);
        if (openbor_in(openbor_legacy_games, game)) {
            if (len != 340 || openbor_get(raw, 0) != 0x00033747) {
                free(raw);
                raw = openbor_legacy_default(&len);
            }
            openbor_apply(raw, 13, 32, openbor_controls_for(game));
        } else if (openbor_in(openbor_mid_games, game)) {
            bool final_fight = !strcmp(game, "final-fight-lns-ultimate");
            bool size_ok = len == 348 || (final_fight && len == 352);
            if (!size_ok || openbor_get(raw, 0) != 0x00033748) {
                free(raw);
                raw = openbor_mid_default(game, &len);
            }
            openbor_apply(raw, 13, 64, openbor_controls_for(game));
        } else if (openbor_in(openbor_modern_games, game)) {
            if (len != 320 || openbor_get(raw, 0) != 0x00033749) {
                free(raw);
                raw = openbor_modern_default(&len);
            }
            openbor_apply(raw, 10, 64, openbor_controls_for(game));
        } else {
            free(raw);
            continue;
        }
        openbor_replace(configs[i].path, raw, len);
        free(raw);
    }
    for (size_t i = 0; i < count; i++) {
        free(configs[i].game);
        free(configs[i].name);
        free(configs[i].path);
    }
    free(configs);
    free(root);
    return 0;
}
#endif
