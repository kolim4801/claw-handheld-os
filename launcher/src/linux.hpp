#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <map>
#include "panels.hpp"
#include <string>
#include <sys/types.h>
#include <vector>

namespace claw {
struct Hardware {
    std::string battery = "--";
    std::vector<std::string> controllers;
};

class Sampler {
public:
    Hardware sample();
};

class PanelService {
public:
    PanelService(const std::string& root, std::function<void(PanelKind)> changed);
    ~PanelService();
    PanelService(const PanelService&) = delete;
    PanelService& operator=(const PanelService&) = delete;
    PanelSnapshot snapshot(PanelKind,int link=0) const;
    void submit(PanelRequest,int view_link=-1);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

bool keyboard_visible();
void keyboard_command(const std::string& command);
void keyboard_action(const std::string& command);

// Kernel uevents: the battery and chargers report capacity and status changes here, so the
// status line needs no timer. Poll fd() and call changed() when it is readable.
class PowerWatcher {
public:
    PowerWatcher();
    ~PowerWatcher();
    PowerWatcher(const PowerWatcher&) = delete;
    PowerWatcher& operator=(const PowerWatcher&) = delete;
    int fd() const { return socket_; }
    bool active() const { return socket_ >= 0; }
    // Reads every queued uevent; true when one came from power_supply or some were lost.
    bool changed();
private:
    int socket_ = -1;
};

// Poll fd() again after dispatch: it normally exposes inotify for the state
// directory and its ancestors, or a one-second retry timer if the target watch
// fails. notify is an idempotent, at-least-once return-to-Home signal for
// home.seq / sdl-home.seq stamp changes on IN_CREATE, IN_CLOSE_WRITE,
// IN_MOVED_TO or IN_Q_OVERFLOW. A non-atomic create then write across dispatches
// may notify twice so empty hard-link publications are never dropped.
// Writers keep `home.seq` and `sdl-home.seq` in place as persistent regular files
// (never unlinked immediately after publication); entries removed before dispatch
// cannot be verified as regular files and clear the cached stamp so the next
// publication triggers.
// Overmounts are outside the local state directory protocol: inotify gives no
// wakeup for them, but the next dispatch checks the directory identity.
class HomeWatcher {
public:
    HomeWatcher(const std::filesystem::path& directory, std::function<void()> notify);
    ~HomeWatcher();
    HomeWatcher(const HomeWatcher&) = delete;
    HomeWatcher& operator=(const HomeWatcher&) = delete;
    int fd() const { return retry_timer_>=0 ? retry_timer_ : watcher_; }
    void dispatch();
private:
    int watcher_ = -1;
    int retry_timer_ = -1;
    std::filesystem::path directory_;
    struct AncestorWatch { int wd; std::vector<std::string> children; };
    std::vector<AncestorWatch> ancestors_;
    int wd_ = -1;
    int dir_fd_ = -1;
    void watch_target(bool force_wd);
    bool watch_ancestors();
    void rebind(bool force_wd);
    bool binding_matches() const;
    void check_stamp(int i);
    struct HomeStamp {
        bool exists=false;
        dev_t dev{};
        ino_t ino{};
        std::int64_t mtime_sec{},mtime_nsec{},ctime_sec{},ctime_nsec{};
        std::string content;
        bool operator==(const HomeStamp& other) const {
            return exists==other.exists && dev==other.dev && ino==other.ino &&
                   mtime_sec==other.mtime_sec && mtime_nsec==other.mtime_nsec &&
                   ctime_sec==other.ctime_sec && ctime_nsec==other.ctime_nsec && content==other.content;
        }
    };
    static HomeStamp read_home_stamp(int dir_fd,const std::filesystem::path& path);
    HomeStamp last_stamp_[2];
    std::function<void()> notify_;
};

// Reports a child's exit through a pidfd in the event loop, so nothing polls while an app or
// game runs: once fd() is readable, dispatch() runs notify (once; fd() is -1 afterwards).
class ExitWatcher {
public:
    ExitWatcher(int pid, std::function<void()> notify);
    ~ExitWatcher();
    ExitWatcher(const ExitWatcher&) = delete;
    ExitWatcher& operator=(const ExitWatcher&) = delete;
    bool active() const { return pidfd_ >= 0; }
    int fd() const { return fired_ ? -1 : pidfd_; }
    void dispatch();
private:
    int pidfd_ = -1;
    bool fired_ = false;
    std::function<void()> notify_;
};

void check_workdir(const std::string& workdir);
// Replace this process with the game's own command (its wrapper blocks until the game
// ends); returns only if that fails.
void exec_game(const std::string& command, const std::string& workdir);
// Replace this process with claw-app-wait for the app supervisor `child`; returns only if that fails.
void exec_app_wait(const std::string& waiter, int child);
// Replace this process with services/build/claw-launch; returns only if that fails.
void exec_launch(const std::string& root, const std::string& command, const std::string& workdir,
                 bool game, const std::string& steam_id, const std::string& game_file);
int launch_child(const std::string& root, const std::string& command,
                 const std::string& workdir, bool game,
                 const std::string& steam_id = {}, const std::string& game_file = {});
bool child_finished(int pid, int& status);
int request_power(bool reboot);
std::string read_file(const std::filesystem::path& path);
void save_diagnostics(const std::filesystem::path& path, uint64_t frames,
                      bool visible, const std::string& page, bool app, bool game=false);
} // namespace claw
