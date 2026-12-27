#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* The unreaped leader reserves the PGID, so killpg(pgid, 0) also sees its zombie. */
static bool group_has_workers(pid_t pgid)
{
    DIR *dir = opendir("/proc");
    if (!dir) return true;
    bool live = false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { live = errno != 0; break; }
        char *end;
        long pid = strtol(entry->d_name, &end, 10);
        if (*end || pid <= 0 || pid == pgid || getpgid((pid_t)pid) != pgid) continue;
        char path[512], buf[512];
        snprintf(path, sizeof path, "%ld/task", pid);
        int tfd = openat(dirfd(dir), path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (tfd < 0) { live = true; break; }
        DIR *tasks = fdopendir(tfd);
        if (!tasks) { close(tfd); live = true; break; }
        bool process_live = false;
        struct dirent *task;
        while ((task = readdir(tasks))) {
            char *task_end;
            if (strtol(task->d_name, &task_end, 10) <= 0 || *task_end) continue;
            snprintf(path, sizeof path, "%s/stat", task->d_name);
            int fd = openat(dirfd(tasks), path, O_RDONLY | O_CLOEXEC);
            if (fd < 0) { process_live = true; break; }
            ssize_t n = read(fd, buf, sizeof buf);
            close(fd);
            const char *paren = n > 0 ? memrchr(buf, ')', (size_t)n) : NULL;
            if (!paren || buf + n - paren < 3 || (paren[2] != 'Z' && paren[2] != 'X')) {
                process_live = true;
                break;
            }
        }
        closedir(tasks);
        if (process_live) { live = true; break; }
    }
    closedir(dir);
    return live;
}
