#include "linux.hpp"
#include "pads.hpp"
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <iostream>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static std::string shell_quote(const std::string& value) {
    std::string result = "'";
    for (char c : value) {
        if (c == '\'') result += "'\\''";
        else result += c;
    }
    return result + "'";
}

static bool readable_system_battery(const std::filesystem::path& supply) {
    std::error_code error;
    for (std::filesystem::directory_iterator it(supply,error),end; !error && it!=end; it.increment(error)) {
        const auto& path=it->path();
        std::string type,scope;
        if (!(std::ifstream(path/"type") >> type) || type!="Battery") continue;
        std::error_code scope_error;
        if (std::filesystem::exists(path/"scope",scope_error) &&
            (!(std::ifstream(path/"scope") >> scope) || scope!="System")) continue;
        int capacity;
        if (!scope_error && (std::ifstream(path/"capacity") >> capacity)) return true;
    }
    return false;
}

int main() {
    // posix_spawn reports a missing claw-launch at once; a started helper must fail instead.
    int pid = 0;
    bool missing = false;
    try {
        pid = claw::launch_child("/missing-candidate", "true", "/", false);
    } catch (const std::runtime_error& error) {
        if (error.what() != std::string("Launch failed: ") + std::strerror(ENOENT)) throw;
        missing = true;
    }
    if (!missing) {
        if (pid <= 0) { std::cerr << "spawn must report a child identity\n"; return 1; }
        int status = -1;
        for (int i=0; i<100 && !claw::child_finished(pid, status); ++i) usleep(10000);
        if (status != 127) { std::cerr << "expected missing helper exit 127, got " << status << '\n'; return 1; }
    }
    claw::Sampler sample;
    const auto hardware = sample.sample();
    if (!readable_system_battery("/sys/class/power_supply")) {
        std::cout << "Skipping real battery assertion: no readable system battery\n";
    } else if (hardware.battery.find('%') == std::string::npos) {
        std::cerr << "real battery reading unavailable\n"; return 1;
    }
    const char* tmp=std::getenv("TMPDIR");
    auto directory=(std::filesystem::path(tmp && *tmp ? tmp : "/tmp")/"claw-panel-test-XXXXXX").string();
    if (!mkdtemp(directory.data())) { std::perror("mkdtemp"); return 1; }
    const std::filesystem::path root(directory);
    {
        const auto supply=root/"power_supply", battery=supply/"BAT0";
        std::filesystem::create_directories(battery);
        std::ofstream(battery/"type") << "Battery\n";
        std::ofstream(battery/"capacity") << "75\n";
        if (!readable_system_battery(supply)) { std::cerr << "Unscoped battery missed\n"; return 1; }
        std::ofstream(battery/"scope") << "Device\n";
        if (readable_system_battery(supply)) { std::cerr << "Device battery counted\n"; return 1; }
        std::ofstream(battery/"scope") << "System\n";
        if (!readable_system_battery(supply)) { std::cerr << "System battery missed\n"; return 1; }
    }
    std::filesystem::create_directories(root/"services/build");
    const auto helper_path=root/"services/build/claw-panels";
    {
        // The watcher has no thread: the event loop polls fd() and calls dispatch().
        unsigned notifications=0;
        claw::HomeWatcher watcher(root,[&]{++notifications;});
        if(watcher.fd()<0) { std::cerr<<"Home watcher inactive\n"; return 1; }
        const auto write=[&](const char* name) { std::ofstream(root/name) << "request"; };
        const auto settle=[&](int milliseconds) { pollfd fd{watcher.fd(),POLLIN,0}; if(poll(&fd,1,milliseconds)>0) watcher.dispatch(); };
        write("unrelated.seq"); settle(50);
        if(notifications!=0) { std::cerr<<"Unrelated state triggered Home\n"; return 1; }
        write("sdl-home.seq"); settle(1000);
        if(notifications!=1) { std::cerr<<"Candidate app return was not observed\n"; return 1; }
        write("home.seq"); settle(1000);
        if(notifications!=2) { std::cerr<<"Physical Home notification was not observed\n"; return 1; }
    }
    {
        // A FIFO stands in for an evdev node: input_events written to it are pad input, a new
        // file in the watched directory is a hotplug change.
        const auto pad=root/"pad", devices=root/"devices";
        std::filesystem::create_directories(devices);
        if(mkfifo(pad.c_str(),0600)!=0) { std::cerr<<"FIFO for pad test failed\n"; return 1; }
        const int reader=open(pad.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
        const int writer=open(pad.c_str(),O_WRONLY|O_NONBLOCK|O_CLOEXEC);
        claw::EventQueue queue;
        {
            claw::Pads pads(queue,devices);
            if(pads.watch_fd()<0) { std::cerr<<"Pad hotplug watch inactive\n"; return 1; }
            const int id=pads.attach_virtual({0x045e,0x028e,"Fixture pad",pad.string()},reader);
            claw::AppEvent event;
            if(!queue.poll(event) || event.type!=claw::EventType::PadAdded || event.which!=id) { std::cerr<<"Pad was not added\n"; return 1; }
            const auto ready=[&](int milliseconds) {
                std::vector<pollfd> fds{{pads.watch_fd(),POLLIN,0}}; pads.poll_fds(fds);
                return poll(fds.data(),fds.size(),milliseconds)>0;
            };
            const auto send=[&](int value) {
                input_event events[2]{};
                events[0].type=EV_KEY; events[0].code=BTN_SOUTH; events[0].value=value;
                events[1].type=EV_SYN; events[1].code=SYN_REPORT;
                return write(writer,events,sizeof events)==static_cast<ssize_t>(sizeof events);
            };
            const auto count=[&](claw::EventType type) {
                unsigned found=0; claw::AppEvent next;
                while(queue.poll(next)) found+=next.type==type && next.which==id && next.code==static_cast<int>(claw::PadButton::South);
                return found;
            };
            if(ready(50)) { std::cerr<<"Idle pad woke the launcher\n"; return 1; }
            if(!send(1) || !ready(1000)) { std::cerr<<"Pad input did not wake the launcher\n"; return 1; }
            pads.update(true);
            if(count(claw::EventType::PadButtonDown)!=1 || !pads.button(id,claw::PadButton::South) || ready(50)) {
                std::cerr<<"Pad input must wake exactly once after draining\n"; return 1;
            }
            send(0); pads.update(false);
            if(count(claw::EventType::PadButtonUp)!=1) { std::cerr<<"Release without focus was dropped\n"; return 1; }
            send(1); pads.update(false);
            if(count(claw::EventType::PadButtonDown)!=0 || pads.button(id,claw::PadButton::South)) {
                std::cerr<<"Press without focus was not dropped\n"; return 1;
            }
            std::ofstream(devices/"event99") << "";
            if(!ready(1000)) { std::cerr<<"New input node was not reported\n"; return 1; }
            pads.update(true);
            if(pads.ids().size()!=1) { std::cerr<<"A non-evdev node was taken for a pad\n"; return 1; }
        }
        close(writer);
    }
    {
        std::ofstream helper(helper_path);
        helper << "#!/bin/sh\npayload=$(cat)\n"
                  "case $payload in *'\"secret\":\"quote\\\" and newline\\u000a\"'*) ;; *) exit 1;; esac\n"
                  "sleep 0.05\n"
                  "printf 'STATE\\t1\\tConnected\\t\\n'\n"
                  "printf 'ITEM\\tAA%%3ABB\\tCaf%%C3%%A9%%09Router\\tSAVED\\t1\\t1\\t0\\n'\n";
    }
    std::filesystem::permissions(helper_path,std::filesystem::perms::owner_all);
    bool success=false;
    {
        std::atomic<int> changed{0};
        claw::PanelService service(root.string(),[&](claw::PanelKind){++changed;});
        service.submit({claw::PanelKind::Wifi,claw::PanelOperation::Connect,"AA:BB","quote\" and newline\n",""});
        for(int i=0;i<200&&service.snapshot(claw::PanelKind::Wifi).busy;++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const auto snapshot=service.snapshot(claw::PanelKind::Wifi);
        success=changed>=2&&!snapshot.busy&&snapshot.error.empty()&&snapshot.items.size()==1&&
            snapshot.items[0].id=="AA:BB"&&snapshot.items[0].label=="Café\tRouter"&&snapshot.items[0].connected;
    }
    if(!success) { std::cerr<<"Async panel protocol/spawn/secret encoding failed\n"; return 1; }
    {
        std::ofstream helper(helper_path);
        helper << "#!/bin/sh\ncat >/dev/null\n"
               << "touch " << shell_quote((root/"started").string()) << "\n"
               << "sleep 0.4\ntouch " << shell_quote((root/"completed").string()) << "\n"
               << "printf 'STATE\\t1\\tComplete\\t\\n'\n";
    }
    {
        claw::PanelService service(root.string(),[](claw::PanelKind){});
        service.submit({claw::PanelKind::Cast,claw::PanelOperation::Connect,"peer:fixture",{}, {}});
        for(int i=0;i<100&&!std::filesystem::exists(root/"started");++i) usleep(10000);
        if(!std::filesystem::exists(root/"started")) { std::cerr<<"Cast helper failed to start\n"; return 1; }
    }
    for(int i=0;i<100&&!std::filesystem::exists(root/"completed");++i) usleep(10000);
    const bool completed=std::filesystem::exists(root/"completed");
    int ignored=0; for(int i=0;i<20;++i) { if(waitpid(-1,&ignored,WNOHANG)>0) break; usleep(10000); }
    std::filesystem::remove_all(root);
    if(!completed) { std::cerr<<"Closing UI interrupted owned cast completion/cleanup\n"; return 1; }
    std::cout << "Linux battery, spawn failure and asynchronous panel checks passed\n";
}
