#define _GNU_SOURCE
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

static int reject(const char *message)
{
    fprintf(stderr, "claw-sudo: %s\n", message);
    return 1;
}

static int self_check(uid_t caller)
{
    if (setegid(getgid()) == -1 || seteuid(caller) == -1)
        return reject("cannot drop effective privileges");
    if (access("/sbin/poweroff", X_OK) != 0 ||
        access("/sbin/reboot", X_OK) != 0)
        return reject("poweroff or reboot is unavailable");

    puts("claw-sudo: allowlist ready (poweroff, reboot, claw-hdmi-edid, claw-touch-panel)");
    return 0;
}

static void close_extra_fds(void)
{
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0)
        return;
#endif

    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0 || limit > 65536)
        limit = 65536;
    for (int fd = 3; fd < limit; ++fd)
        close(fd);
}

int main(int argc, char **argv)
{
    uid_t caller = getuid();
    char *exec_argv[] = {NULL, NULL, NULL};
    char *const clean_env[] = {"PATH=/sbin:/usr/sbin:/bin:/usr/bin", "LC_ALL=C", NULL};

    if (caller != 0 && caller != 1000)
        return reject("caller is not allowed");
    if (argc == 2 && strcmp(argv[1], "--self-check") == 0)
        return self_check(caller);
    if (argc < 3 || strcmp(argv[1], "-n") != 0)
        return reject("expected -n and an allowed command");

    if (argc == 3 && (strcmp(argv[2], "/usr/bin/poweroff") == 0 ||
                      strcmp(argv[2], "/sbin/poweroff") == 0)) {
        exec_argv[0] = "/sbin/poweroff";
    } else if (argc == 3 && (strcmp(argv[2], "/usr/bin/reboot") == 0 ||
                             strcmp(argv[2], "/sbin/reboot") == 0)) {
        exec_argv[0] = "/sbin/reboot";
    } else if (argc == 4 && strcmp(argv[2], "/usr/local/bin/claw-hdmi-edid") == 0 &&
               (strcmp(argv[3], "apply") == 0 || strcmp(argv[3], "clear") == 0)) {
        exec_argv[0] = "/usr/local/bin/claw-hdmi-edid";
        exec_argv[1] = argv[3];
    } else if (argc == 4 && strcmp(argv[2], "/usr/local/sbin/claw-touch-panel") == 0 &&
               (strcmp(argv[3], "on") == 0 || strcmp(argv[3], "off") == 0)) {
        exec_argv[0] = "/usr/local/sbin/claw-touch-panel";
        exec_argv[1] = argv[3];
    } else {
        return reject("command is not allowed");
    }

    close_extra_fds();
    if ((setgroups(0, NULL) == -1 && geteuid() == 0) ||
        setgid(0) == -1 || setuid(0) == -1 ||
        geteuid() != 0 || getuid() != 0 || getegid() != 0 || getgid() != 0)
        return reject("cannot establish root credentials");

    execve(exec_argv[0], exec_argv, clean_env);
    perror("claw-sudo: execve");
    return 127;
}
