#pragma once

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

static void close_from(int min_fd)
{
#ifdef SYS_close_range
    if (syscall(SYS_close_range, (unsigned)min_fd, ~0U, 0) == 0) return;
#endif
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(dir);
            if (!entry) {
                int err = errno;
                closedir(dir);
                if (!err) return;
                break;
            }
            char *end;
            long fd = strtol(entry->d_name, &end, 10);
            if (!*end && fd >= min_fd && fd <= INT_MAX && fd != dirfd(dir)) close((int)fd);
        }
    }
    long limit = sysconf(_SC_OPEN_MAX);
    if (limit < 0 || limit > 65536) limit = 65536;
    for (int fd = min_fd; fd < limit; fd++) close(fd);
}
