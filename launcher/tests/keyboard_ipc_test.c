#include "control-ipc.h"
#include "keyboard_check.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned commands;
static char last[128];
static void received(void *data, const char *line)
{
    CHECK(data == &commands);
    commands++;
    snprintf(last, sizeof(last), "%s", line);
}
int main(void)
{
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    char directory[PATH_MAX - sizeof("/control.fifo")];
    int length = snprintf(directory, sizeof(directory), "%s/claw-keyboard-ipc-XXXXXX", tmp);
    CHECK(length > 0 && (size_t)length < sizeof(directory));
    CHECK(mkdtemp(directory));
    char path[PATH_MAX], state[PATH_MAX], symlink_path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/control.fifo", directory);
    snprintf(state, sizeof(state), "%s/state.json", directory);
    snprintf(symlink_path, sizeof(symlink_path), "%s/link", directory);
    struct control_ipc ipc = {.fd = -1};
    int opened = control_ipc_open(&ipc, path);
    if (opened) perror("control_ipc_open");
    CHECK(opened == 0);
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 0777) == 0600);
    struct control_ipc other = {.fd = -1};
    CHECK(control_ipc_open(&other, path) == -1); /* The candidate keyboard is the only reader. */
    int writer = open(path, O_WRONLY | O_NONBLOCK);
    CHECK(writer >= 0);
    CHECK(write(writer, "ri", 2) == 2);
    control_ipc_drain(&ipc, &commands, received);
    CHECK(commands == 0);
    CHECK(write(writer, "ght\naccept\n", 11) == 11);
    control_ipc_drain(&ipc, &commands, received);
    CHECK(commands == 2 && !strcmp(last, "accept"));
    char large[220]; memset(large, 'x', sizeof(large));
    CHECK(write(writer, large, sizeof(large)) == sizeof(large));
    CHECK(write(writer, "\nleft\n", 6) == 6);
    control_ipc_drain(&ipc, &commands, received);
    CHECK(commands == 3 && !strcmp(last, "left")); /* Oversize input cannot become another command. */
    close(writer);
    control_ipc_drain(&ipc, &commands, received);
    CHECK(commands == 3);
    CHECK(control_ipc_state(state, 1234, true, "german", 1, "quote\"\\\nü") == 0);
    CHECK(stat(state, &st) == 0 && (st.st_mode & 0777) == 0600);
    FILE *file = fopen(state, "r"); CHECK(file);
    char contents[512]; size_t n = fread(contents, 1, sizeof(contents), file); fclose(file);
    fwrite(contents, 1, n, stdout);
    CHECK(symlink(path, symlink_path) == 0);
    CHECK(control_ipc_open(&other, symlink_path) == -1);
    control_ipc_close(&ipc);
    CHECK(access(path, F_OK) == -1);
    control_ipc_close(&ipc);
    unlink(state); unlink(symlink_path);
    char lock_path[PATH_MAX + 6];
    snprintf(lock_path, sizeof(lock_path), "%s.lock", path);
    unlink(lock_path);
    snprintf(lock_path, sizeof(lock_path), "%s.lock", symlink_path);
    unlink(lock_path);
    CHECK(rmdir(directory) == 0);
    return 0;
}
