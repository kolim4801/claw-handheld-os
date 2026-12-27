// claw-app-wait: what the launcher becomes once Browser or Terminal is in front.
// It keeps the session loop waiting for the app's supervisor (still this
// process's child after exec) at a fraction of the launcher's memory, and
// forwards TERM/INT/HUP so the bridge's B and the Home key can end the app.
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <initializer_list>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
volatile std::sig_atomic_t child = 0;
void forward(int number) {
    const int saved = errno;
    const pid_t target = child;
    if (target > 0) {
        siginfo_t info{};
        int result;
        do {
            result = waitid(P_PID, static_cast<id_t>(target), &info, WEXITED | WNOHANG | WNOWAIT);
        } while (result < 0 && errno == EINTR);
        if (result == 0 && info.si_pid == 0) kill(target, number);
    }
    errno = saved;
}
}  // namespace

int main(int argc, char** argv) {
    // The launcher already ignores late browser notifications across exec.
    std::signal(SIGUSR1, SIG_IGN);
    if (argc != 2) return 2;
    child = static_cast<pid_t>(std::strtol(argv[1], nullptr, 10));
    if (child <= 0) return 2;
    struct sigaction action {};
    action.sa_handler = forward;
    sigemptyset(&action.sa_mask);
    sigset_t mask;
    sigemptyset(&mask);
    for (const int number : {SIGTERM, SIGINT, SIGHUP}) {
        sigaddset(&mask, number);
        if (sigaction(number, &action, nullptr) < 0) return 1;
    }
    // Deliver signals held across exec only after every forwarding handler is ready.
    if (sigprocmask(SIG_UNBLOCK, &mask, nullptr) < 0) return 1;
    // Drop every descriptor inherited from the launcher (Wayland, GPU, input),
    // so its window and devices go away now, not when the app ends.
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3U, ~0U, 0U) != 0)
#endif
    {
        DIR* dir = opendir("/proc/self/fd");
        if (!dir) dir = opendir("/dev/fd");
        if (dir) {
            const int keep = dirfd(dir);
            while (const auto* entry = readdir(dir)) {
                const char* name = entry->d_name;
                if (*name < '0' || *name > '9') continue;
                char* end = nullptr;
                errno = 0;
                const long fd = std::strtol(name, &end, 10);
                if (!errno && !*end && fd >= 3 && fd <= INT_MAX && fd != keep)
                    close(static_cast<int>(fd));
            }
            closedir(dir);
        } else {
            std::fputs("claw-app-wait: cannot close inherited descriptors "
                       "(close_range, /proc/self/fd and /dev/fd unavailable)\n", stderr);
        }
    }
    // Keep the PID reserved until the forwarding handler has been disarmed.
    const pid_t target = child;
    siginfo_t info{};
    int ready;
    do { ready = waitid(P_PID, target, &info, WEXITED | WNOWAIT); } while (ready < 0 && errno == EINTR);
    child = 0;
    if (ready < 0) return 1;
    int status = 0;
    while (waitpid(target, &status, 0) < 0) if (errno != EINTR) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
