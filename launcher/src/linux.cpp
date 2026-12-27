#include "linux.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iomanip>
#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <list>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <signal.h>
#include <stdexcept>
#include <fcntl.h>
#include <linux/netlink.h>
#include <poll.h>
#include <spawn.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
namespace claw {

std::string read_file(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) return {};
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

PowerWatcher::PowerWatcher() {
    socket_=socket(AF_NETLINK,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,NETLINK_KOBJECT_UEVENT);
    if(socket_<0) return;
    sockaddr_nl address{}; address.nl_family=AF_NETLINK; address.nl_groups=1;  // kernel uevents
    if(bind(socket_,reinterpret_cast<sockaddr*>(&address),sizeof address)<0) { close(socket_); socket_=-1; }
}
PowerWatcher::~PowerWatcher() { if(socket_>=0) close(socket_); }
bool PowerWatcher::changed() {
    bool power=false; char message[8192];
    for(;;) {
        const auto size=recv(socket_,message,sizeof message-1,0);
        if(size<0) {
            if(errno==EINTR) continue;
            if(errno==ENOBUFS) { power=true; continue; }  // overflowed while hidden: re-read anyway
            break;
        }
        message[size]='\0';
        // "action@devpath" followed by NUL-separated KEY=VALUE lines
        for(std::size_t i=0;i<static_cast<std::size_t>(size);i+=std::strlen(message+i)+1)
            if(std::strcmp(message+i,"SUBSYSTEM=power_supply")==0) power=true;
    }
    return power;
}

Hardware Sampler::sample() {
    Hardware result;
    bool battery=false,ac=false;
    try {
        std::error_code error;
        const std::filesystem::path supply("/sys/class/power_supply");
        for (std::filesystem::directory_iterator it(supply,error),end; !error && it!=end; it.increment(error)) {
            try {
                const auto& path=it->path();
                const auto type=read_file(path/"type");
                if (!battery && type.find("Battery")==0) {
                    std::error_code scope_error;
                    const bool scoped=std::filesystem::exists(path/"scope",scope_error);
                    if (scope_error) continue;
                    if (scoped) {
                        std::ifstream scope(path/"scope");
                        std::string value;
                        if (!std::getline(scope,value) || value!="System") continue;
                    }
                    const int capacity=std::clamp(std::stoi(read_file(path/"capacity")),0,100);
                    const auto state=read_file(path/"status");
                    result.battery=std::to_string(capacity)+"%";
                    if (state.find("Charging")==0) result.battery+=" CHG";
                    else if (state.find("Full")==0) result.battery+=" FULL";
                    battery=true;
                } else if (!ac && (type.find("Mains")==0 || type.find("USB")==0)) {
                    ac=std::stoi(read_file(path/"online"))>0;
                }
                if (battery && ac) break;
            } catch (const std::exception&) {} // A supply can disappear between reads.
        }
    } catch (const std::exception&) {}
    if (ac) result.battery+=" AC";
    return result;
}

namespace {
void scrub_secret(std::string& value) noexcept {
    if(value.empty()) return;
    explicit_bzero(value.data(),value.size());
    value.clear();
}

struct SecretWiper {
    std::string& value;
    ~SecretWiper() { scrub_secret(value); }
};

// Match claw-panels' u8_replace: consume only the malformed prefix on error.
template<class Buffer>
std::size_t append_utf8(Buffer& out,std::string_view bytes,std::string_view replacement) {
    const auto lead=static_cast<unsigned char>(bytes[0]);
    if(lead<0x80) { out+=bytes[0]; return 1; }
    if(lead<0xc2 || lead>0xf4) { out+=replacement; return 1; }
    const std::size_t length=lead<0xe0 ? 2 : lead<0xf0 ? 3 : 4;
    unsigned low=lead==0xe0 ? 0xa0 : lead==0xf0 ? 0x90 : 0x80;
    unsigned high=lead==0xed ? 0x9f : lead==0xf4 ? 0x8f : 0xbf;
    for(std::size_t i=1;i<length;++i) {
        const unsigned c=i<bytes.size() ? static_cast<unsigned char>(bytes[i]) : 0;
        if(c<low || c>high) { out+=replacement; return i; }
        low=0x80;
        high=0xbf;
    }
    out.append(bytes.data(),length);
    return length;
}

template<class Buffer>
void append_json_string(Buffer& out,std::string_view value) {
    out+='"';
    const char* hex="0123456789abcdef";
    for(std::size_t i=0;i<value.size();++i) {
        const auto c=static_cast<unsigned char>(value[i]);
        if(c>=0x80) {
            i+=append_utf8(out,value.substr(i),"\\ufffd")-1;
            continue;
        }
        if(c=='\"' || c=='\\') { out+='\\'; out+=c; }
        else if(c<32) { out+="\\u00"; out+=hex[c>>4]; out+=hex[c&15]; }
        else out+=c;
    }
    out+='"';
}
std::string json_escape(std::string_view value) {
    std::string quoted;
    append_json_string(quoted,value);
    return quoted;
}

std::string unescape(const std::string& value) {
    std::string out;
    auto digit=[](char c) { return c>='0'&&c<='9'?c-'0':c>='A'&&c<='F'?c-'A'+10:c>='a'&&c<='f'?c-'a'+10:-1; };
    for(std::size_t i=0;i<value.size();++i) {
        if(value[i]=='%' && i+2<value.size()) {
            const int high=digit(value[i+1]),low=digit(value[i+2]);
            if(high>=0&&low>=0) { out+=static_cast<char>(high*16+low); i+=2; continue; }
        }
        out+=value[i];
    }
    std::string normalized;
    std::string_view bytes=out;
    while(!bytes.empty()) bytes.remove_prefix(append_utf8(normalized,bytes,"\xef\xbf\xbd"));
    return normalized;
}
PanelSnapshot decode_panel(PanelKind kind,const std::string& data) {
    PanelSnapshot result; result.kind=kind;
    bool saw_state=false;
    std::istringstream input(data); std::string line;
    while(std::getline(input,line)) {
        std::vector<std::string> values;
        std::size_t begin=0;
        do {
            const auto end=line.find('\t',begin);
            values.push_back(unescape(line.substr(begin,end==std::string::npos?end:end-begin)));
            if(end==std::string::npos) break;
            begin=end+1;
        } while(true);
        // A trailing field carries the Wi-Fi cards when more than one is plugged in.
        if(values.size()>=4 && values[0]=="STATE" && (values[1]=="0" || values[1]=="1")) {
            saw_state=true; result.enabled=values[1]=="1"; result.status=values[2]; result.error=values[3];
            if(values.size()==5 && values[4].size()==1 && values[4][0]>='1' && values[4][0]<='3') result.adapters=values[4][0]-'0';
        } else if((values.size()==7 || values.size()==8) && values[0]=="ITEM" && result.items.size()<1024) {
            const int links=values.size()==8 && values[7].size()==1 && values[7][0]>='0' && values[7][0]<='7'?values[7][0]-'0':0;
            result.items.push_back({values[1],values[2],values[3],values[4]=="1",values[5]=="1",values[6]=="1",links});
        }
    }
    if(!saw_state) throw std::runtime_error("Invalid system response");
    return result;
}
const char* panel_kind(PanelKind kind) {
    switch(kind) { case PanelKind::Wifi:return "Wifi"; case PanelKind::Bluetooth:return "Bluetooth"; case PanelKind::Cast:return "Cast";
        case PanelKind::Lanes:return "Lanes"; }
    return "Wifi";
}
const char* panel_operation(PanelOperation action) {
    switch(action) { case PanelOperation::Refresh:return "Refresh"; case PanelOperation::Scan:return "Scan";
        case PanelOperation::Toggle:return "Toggle"; case PanelOperation::Connect:return "Connect";
        case PanelOperation::Disconnect:return "Disconnect"; case PanelOperation::Forget:return "Forget"; }
    return "Refresh";
}
// Serialize allocation and relocation with launch-time changes to stdin.
std::mutex stdio_mutex;
int move_above_stdio(int fd) {
    if(fd<0 || fd>STDERR_FILENO) return fd;
    const int moved=fcntl(fd,F_DUPFD_CLOEXEC,3);
    close(fd);
    return moved;
}

constexpr std::size_t max_output=256*1024;
constexpr std::size_t panel_request_limit=16384; // claw-panels REQUEST_LIMIT

static long long monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC,&now);
    return 1000LL*now.tv_sec+now.tv_nsec/1000000;
}

static bool panel_pipe(int& reader,int& writer) {
    int fds[2];
    if(pipe2(fds,O_CLOEXEC)<0) return false;
    reader=move_above_stdio(fds[0]);
    writer=move_above_stdio(fds[1]);
    if(reader>=0 && writer>=0) return true;
    if(reader>=0) close(reader);
    if(writer>=0) close(writer);
    reader=writer=-1;
    return false;
}

struct PanelPipes {
    int output=-1, child_out=-1;
    ~PanelPipes() {
        if(output>=0) close(output);
        if(child_out>=0) close(child_out);
    }
};

struct DetachedReaper {
    std::mutex lock;
    std::condition_variable wake;
    std::vector<pid_t> pids;
    bool running=false;

    void sweep_locked() {
        pids.erase(std::remove_if(pids.begin(),pids.end(),[](pid_t p) {
            int status;
            const auto w=waitpid(p,&status,WNOHANG);
            return (w==p && (WIFEXITED(status) || WIFSIGNALED(status))) || (w<0 && errno==ECHILD);
        }),pids.end());
    }
    void ensure_thread_locked() {
        if(pids.empty() || running) return;
        try {
            std::thread([this] { run(); }).detach();
            running=true;
        } catch(...) {} // Keep the PIDs for the next sweep.
    }
    void add(pid_t pid) {
        std::lock_guard<std::mutex> hold(lock);
        sweep_locked();
        pids.push_back(pid);
        ensure_thread_locked();
        wake.notify_one();
    }
    bool sweep() {
        std::lock_guard<std::mutex> hold(lock);
        sweep_locked();
        ensure_thread_locked();
        return pids.empty() || running;
    }
    void run() {
        std::unique_lock<std::mutex> hold(lock);
        while(!pids.empty()) {
            sweep_locked();
            if(pids.empty()) break;
            wake.wait_for(hold,std::chrono::milliseconds(100));
        }
        running=false;
    }
};

DetachedReaper& detached_reaper() {
    // The reaper can outlive every PanelService and run during static teardown.
    static auto* reaper=new DetachedReaper();
    return *reaper;
}

struct PanelChild {
    pid_t pid;
    bool reaped=false, active=true;
    int pidfd=-1;
    void terminate(int grace) noexcept {
        if(!active) return;
        if(!reaped) {
            // Keep the leader unreaped to pin the group ID through SIGKILL.
            kill(-pid,SIGTERM);
            const auto until=monotonic_ms()+grace;
            for(;;) {
                const auto left=until-monotonic_ms();
                if(left<=0) break;
                poll(nullptr,0,static_cast<int>(std::min(50LL,left)));
            }
            kill(-pid,SIGKILL);
            reap();
        }
        active=false;
    }
    void reap() noexcept {
        if(reaped) return;
        const auto until=monotonic_ms()+200;
        for(;;) {
            int status;
            const auto w=waitpid(pid,&status,WNOHANG);
            if((w==pid && (WIFEXITED(status) || WIFSIGNALED(status))) || (w<0 && errno==ECHILD)) {
                reaped=true;
                return;
            }
            const auto left=until-monotonic_ms();
            if(left<=0) break;
            poll(nullptr,0,static_cast<int>(std::min(10LL,left)));
        }
        detach();
    }
    void detach() noexcept {
        if(!reaped) detached_reaper().add(pid);
        active=false;
    }
    ~PanelChild() {
        if(active) terminate(200);
        if(pidfd>=0) close(pidfd);
    }
};

struct SecretPage {
    // Three 1024-byte fields may each expand sixfold during JSON escaping.
    static constexpr std::size_t mapped_size=24576, field_limit=1024;
    char* data=nullptr;
    std::size_t size=0;
    SecretPage() {
        void* p=mmap(nullptr,mapped_size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        if(p==MAP_FAILED) return;
        data=static_cast<char*>(p);
        if(madvise(data,mapped_size,MADV_DONTFORK)<0 ||
           madvise(data,mapped_size,MADV_DONTDUMP)<0) reset();
    }
    SecretPage(const SecretPage&)=delete;
    SecretPage& operator=(const SecretPage&)=delete;
    ~SecretPage() { reset(); }
    void reset() noexcept {
        if(!data) return;
        explicit_bzero(data,mapped_size);
        munmap(data,mapped_size);
        data=nullptr;
        size=0;
    }
    void append(const char* bytes,std::size_t n) {
        if(n>mapped_size-size) throw std::length_error("System request too large");
        std::memcpy(data+size,bytes,n);
        size+=n;
    }
    void operator+=(std::string_view text) { append(text.data(),text.size()); }
    void operator+=(char c) { append(&c,1); }
};

struct PanelInput {
    SecretPage& page;
    int reader=-1,writer=-1;
    std::size_t sent=0;
    void close_reader() noexcept {
        if(reader>=0) close(reader);
        reader=-1;
    }
    void finish() noexcept {
        page.reset();
        if(writer>=0) close(writer);
        writer=-1;
    }
    ~PanelInput() {
        close_reader();
        finish();
    }
    void send_chunk() {
        // The helper may close stdin between POLLOUT and write.
        sigset_t blocked,previous,pending;
        sigemptyset(&blocked);
        sigaddset(&blocked,SIGPIPE);
        if(pthread_sigmask(SIG_BLOCK,&blocked,&previous)!=0)
            throw std::runtime_error("System input unavailable");
        const bool had_pending=sigpending(&pending)==0 && sigismember(&pending,SIGPIPE)==1;
        const auto n=write(writer,page.data+sent,page.size-sent);
        const int error=errno;
        if(n<0 && error==EPIPE && !had_pending) {
            const timespec zero{};
            while(sigtimedwait(&blocked,nullptr,&zero)<0 && errno==EINTR) {}
        }
        pthread_sigmask(SIG_SETMASK,&previous,nullptr);
        if(n<0 && (error==EAGAIN || error==EINTR)) return;
        if(n<=0) throw std::runtime_error("System input unavailable");
        sent+=static_cast<std::size_t>(n);
        if(sent==page.size) finish();
    }
};

struct PendingItem {
    PanelKind kind;
    PanelOperation operation;
    int link;
    SecretPage page;
    explicit PendingItem(const PanelRequest& request);
};

PendingItem::PendingItem(const PanelRequest& request)
    :kind(request.kind),operation(request.operation),link(request.link) {
    if(!page.data) return;
    page+="{\"kind\":"; append_json_string(page,panel_kind(kind));
    page+=",\"operation\":"; append_json_string(page,panel_operation(operation));
    page+=",\"id\":"; append_json_string(page,request.id);
    page+=",\"name\":"; append_json_string(page,request.name);
    if(link>0 && link<=3) {
        page+=",\"link\":\"";
        page+=static_cast<char>('0'+link);
        page+='"';
    }
    page+=",\"secret\":"; append_json_string(page,request.secret);
    page+='}';
}

std::string panel_command(const std::string& root,PendingItem& request,std::atomic<bool>& stop) {
    auto& page=request.page;
    PanelInput input{page};
    if(root.empty() || root.front()!='/' || root.find('\0')!=std::string::npos)
        throw std::runtime_error("Panel root unavailable");
    if(!page.data) throw std::runtime_error("System input unavailable");
    PanelPipes pipes;
    std::string program=root+"/services/build/claw-panels";
    const bool allow_detached_cast=request.kind==PanelKind::Cast &&
        (request.operation==PanelOperation::Connect || request.operation==PanelOperation::Disconnect);
    std::unique_lock<std::mutex> descriptors(stdio_mutex);
    if(!panel_pipe(input.reader,input.writer) || fcntl(input.writer,F_SETFL,O_NONBLOCK)<0)
        throw std::runtime_error("System input unavailable");
    if(!panel_pipe(pipes.output,pipes.child_out) || fcntl(pipes.output,F_SETFL,O_NONBLOCK)<0)
        throw std::runtime_error("System output unavailable");
    char* argv[]={program.data(),const_cast<char*>("--kind"),
        const_cast<char*>(panel_kind(request.kind)),const_cast<char*>("--operation"),
        const_cast<char*>(panel_operation(request.operation)),nullptr};
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attr;
    if(posix_spawn_file_actions_init(&actions)!=0) throw std::runtime_error("System service could not start");
    if(posix_spawnattr_init(&attr)!=0) {
        posix_spawn_file_actions_destroy(&actions);
        throw std::runtime_error("System service could not start");
    }
    sigset_t defaults;
    sigemptyset(&defaults);
    sigaddset(&defaults,SIGPIPE);
    sigaddset(&defaults,SIGCHLD);
    int rc=posix_spawn_file_actions_addchdir_np(&actions,root.c_str());
    if(!rc) rc=posix_spawn_file_actions_adddup2(&actions,input.reader,STDIN_FILENO);
    if(!rc) rc=posix_spawn_file_actions_adddup2(&actions,pipes.child_out,STDOUT_FILENO);
    if(!rc) rc=posix_spawn_file_actions_addopen(&actions,STDERR_FILENO,"/dev/null",O_WRONLY,0);
    if(!rc) rc=posix_spawnattr_setpgroup(&attr,0);
    if(!rc) rc=posix_spawnattr_setsigdefault(&attr,&defaults);
    if(!rc) rc=posix_spawnattr_setflags(&attr,POSIX_SPAWN_SETPGROUP|POSIX_SPAWN_SETSIGDEF);
    pid_t pid=-1;
    if(!rc) rc=posix_spawn(&pid,program.c_str(),&actions,&attr,argv,environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    input.close_reader();
    close(pipes.child_out);
    pipes.child_out=-1;
    if(rc) throw std::runtime_error("System service could not start");
    PanelChild child{pid};
#ifdef SYS_pidfd_open
    const int pidfd=static_cast<int>(syscall(SYS_pidfd_open,pid,0));
    child.pidfd=move_above_stdio(pidfd);
    if(pidfd>STDERR_FILENO && fcntl(child.pidfd,F_SETFD,FD_CLOEXEC)<0) {
        close(child.pidfd);
        child.pidfd=-1;
    }
#endif
    descriptors.unlock();
    const auto deadline=monotonic_ms()+140000;
    bool exited=false;
    std::string output;
    char buffer[4096];
    auto drain=[&] {
        while(pipes.output>=0) {
            if(stop.load()) return;
            if(monotonic_ms()>=deadline) {
                child.terminate(1000);
                throw std::runtime_error("System service timed out");
            }
            const auto n=read(pipes.output,buffer,sizeof buffer);
            if(n<0 && errno==EINTR) continue;
            if(n<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) break;
            if(n<0) throw std::runtime_error("System service failed");
            if(!n) { close(pipes.output); pipes.output=-1; break; }
            if(output.size()+static_cast<std::size_t>(n)>max_output) {
                child.terminate(200);
                throw std::runtime_error("System response too large");
            }
            output.append(buffer,static_cast<std::size_t>(n));
        }
    };
    for(;;) {
        if(stop.load()) {
            if(allow_detached_cast) child.detach();
            else child.terminate(200);
            return {};
        }
        const auto left=deadline-monotonic_ms();
        if(left<=0) {
            child.terminate(1000);
            throw std::runtime_error("System service timed out");
        }
        pollfd fds[]={{pipes.output,POLLIN,0},{input.writer,POLLOUT,0},
                      {exited ? -1 : child.pidfd,POLLIN,0}};
        const int ready=poll(fds,3,static_cast<int>(std::min(left,50LL)));
        if(ready<0 && errno!=EINTR) throw std::runtime_error("System service failed");
        if(stop.load()) continue;
        if(fds[1].revents & (POLLERR|POLLHUP|POLLNVAL)) throw std::runtime_error("System input unavailable");
        if(fds[1].revents & POLLOUT) input.send_chunk();
        if(fds[0].revents & POLLNVAL) throw std::runtime_error("System service failed");
        if(fds[0].revents & (POLLIN|POLLHUP|POLLERR)) drain();
        if(!exited && (child.pidfd<0 || pipes.output<0 || fds[2].revents)) {
            siginfo_t info{};
            int result;
            do { result=waitid(P_PID,static_cast<id_t>(pid),&info,WEXITED|WNOHANG|WNOWAIT); }
            while(result<0 && errno==EINTR);
            if(result<0) {
                if(errno==ECHILD) child.reaped=true;
                throw std::runtime_error("System service failed");
            }
            if(info.si_pid==pid) {
                if(info.si_code!=CLD_EXITED || info.si_status!=0) {
                    child.terminate(200);
                    throw std::runtime_error("System service failed");
                }
                exited=true;
                if(allow_detached_cast) drain();
            }
        }
        // Keep the group ID pinned while descendants can still hold stdout open.
        if(!exited || (pipes.output>=0 && !allow_detached_cast)) continue;
        if(stop.load()) continue;
        if(input.writer>=0) throw std::runtime_error("System input unavailable");
        int status;
        pid_t waited;
        do { waited=waitpid(pid,&status,WNOHANG); } while(waited<0 && errno==EINTR);
        if(waited!=pid) {
            if(waited<0 && errno==ECHILD) child.reaped=true;
            throw std::runtime_error("System service failed");
        }
        child.reaped=true;
        child.active=false;
        return output;
    }
}
} // namespace

struct PanelService::Impl {
    std::string root;
    std::function<void(PanelKind)> changed;
    mutable std::mutex lock;
    std::condition_variable wake;
    std::list<PendingItem> pending;
    std::array<PanelSnapshot,panel_kind_count> data;
    std::array<const char*,panel_kind_count> busy_status{};
    int wifi_link=0; // Scope of the cached Wi-Fi view, independent of Connect's target.
    int wifi_rejected_link=0;
    const char* wifi_rejection=nullptr;
    std::atomic<bool> stop{false};
    std::thread worker;
    Impl(std::string path,std::function<void(PanelKind)> callback):root(std::move(path)),changed(std::move(callback)) {
        {
            std::lock_guard<std::mutex> hold(stdio_mutex);
            std::error_code ec;
            const auto absolute=std::filesystem::absolute(root,ec);
            if(!ec) root=absolute.string();
        }
        for(int i=0;i<panel_kind_count;++i) data[i].kind=static_cast<PanelKind>(i);
        worker=std::thread([this] {
            std::string action_error;
            while(!stop.load()) {
                const bool reaper_ready=detached_reaper().sweep();
                std::list<PendingItem> active;
                { std::unique_lock<std::mutex> hold(lock);
                  const auto ready=[this]{return stop.load()||!pending.empty();};
                  if(reaper_ready) wake.wait(hold,ready);
                  else if(!wake.wait_for(hold,std::chrono::milliseconds(200),ready)) continue;
                  if(stop.load()) break;
                  active.splice(active.end(),pending,pending.begin()); }
                auto& request=active.front();
                PanelSnapshot next;
                bool failed=false;
                try { next=decode_panel(request.kind,panel_command(root,request,stop)); }
                catch(const std::exception& error) { failed=true; next.error=error.what(); }
                {
                    std::lock_guard<std::mutex> hold(lock);
                    auto& state=data[static_cast<int>(request.kind)];
                    if(request.kind==PanelKind::Wifi) {
                        const auto discovery=[](const PendingItem& job) {
                            return job.operation==PanelOperation::Refresh || job.operation==PanelOperation::Scan;
                        };
                        if(request.link!=wifi_link) {
                            if(discovery(request)) continue;
                            if(std::none_of(pending.begin(),pending.end(),[&](const PendingItem& job) {
                                return job.kind==PanelKind::Wifi && job.link==wifi_link && discovery(job);
                            })) {
                                PanelRequest refresh;
                                refresh.link=wifi_link;
                                pending.emplace_back(refresh);
                            }
                        }
                        next.busy=std::any_of(pending.begin(),pending.end(),[](const PendingItem& job) {
                            return job.kind==PanelKind::Wifi;
                        });
                        if(!discovery(request) && !next.error.empty()) {
                            if(!action_error.empty()) action_error+="; ";
                            action_error+=next.error;
                        }
                        if(!action_error.empty())
                            next.error=discovery(request) && !next.error.empty() ? action_error+"; "+next.error : action_error;
                    }
                    if(failed || (request.kind==PanelKind::Wifi && request.link!=wifi_link)) {
                        state.busy=next.busy;
                        state.error=std::move(next.error);
                    } else state=std::move(next);
                    if(request.kind==PanelKind::Wifi && !state.busy) action_error.clear();
                }
                if(!stop.load()) changed(request.kind);
            }
        });
    }
    ~Impl() {
        {
            std::lock_guard<std::mutex> hold(lock);
            stop.store(true);
            pending.clear();
            wake.notify_all();
        }
        if(worker.joinable()) worker.join();
        detached_reaper().sweep();
    }
};
PanelService::PanelService(const std::string& root,std::function<void(PanelKind)> changed):impl_(std::make_unique<Impl>(root,std::move(changed))) {}
PanelService::~PanelService() = default;
PanelSnapshot PanelService::snapshot(PanelKind kind,int link) const {
    std::lock_guard<std::mutex> hold(impl_->lock);
    const auto index=static_cast<int>(kind);
    const bool wifi=kind==PanelKind::Wifi;
    auto result=wifi && link!=impl_->wifi_link ? PanelSnapshot{} : impl_->data[index];
    if(wifi && impl_->wifi_rejection && link==impl_->wifi_rejected_link)
        result.error=impl_->wifi_rejection;
    if(result.busy && impl_->busy_status[index]) result.status=impl_->busy_status[index];
    return result;
}
void PanelService::submit(PanelRequest request,int view_link) {
    SecretWiper request_wiper{request.secret};
    std::list<PendingItem> prepared;
    const char* error=nullptr;
    {
        if(request.id.size()>SecretPage::field_limit || request.name.size()>SecretPage::field_limit ||
           request.secret.size()>SecretPage::field_limit) {
            error="System request field too large";
        } else {
            prepared.emplace_back(request);
            const auto& page=prepared.front().page;
            if(!page.data) error="System input unavailable";
            else if(page.size>panel_request_limit) error="System request too large";
        }
    }
    scrub_secret(request.secret);
    const auto kind=request.kind;
    if(view_link<0) view_link=request.link;
    const bool discovery=request.operation==PanelOperation::Refresh || request.operation==PanelOperation::Scan;
    if(kind==PanelKind::Wifi && discovery) view_link=request.link;
    if(error) {
        prepared.clear();
        {
            std::lock_guard<std::mutex> hold(impl_->lock);
            if(impl_->stop.load()) return;
            if(kind==PanelKind::Wifi) {
                impl_->wifi_rejected_link=view_link;
                impl_->wifi_rejection=error;
            } else impl_->data[static_cast<int>(kind)].error=error;
        }
        impl_->changed(kind);
        return;
    }
    {
        std::lock_guard<std::mutex> hold(impl_->lock);
        if(impl_->stop.load()) return;
        auto& state=impl_->data[static_cast<int>(kind)];
        const bool switching=kind==PanelKind::Wifi && view_link!=impl_->wifi_link;
        if(state.busy && !(switching && discovery)) return;
        if(switching) {
            // Replace queued discovery work only. Never discard a requested connection change.
            auto& pending=impl_->pending;
            for(auto it=pending.begin();it!=pending.end();) {
                if(it->kind==PanelKind::Wifi && (it->operation==PanelOperation::Refresh ||
                                                 it->operation==PanelOperation::Scan)) {
                    it=pending.erase(it);
                } else ++it;
            }
            impl_->wifi_link=view_link;
            state=PanelSnapshot{};
        }
        if(kind==PanelKind::Wifi) impl_->wifi_rejection=nullptr;
        impl_->pending.splice(impl_->pending.end(),prepared);
        state.busy=true;
        state.error.clear();
        // Keep the last successful status intact if the helper fails.
        impl_->busy_status[static_cast<int>(kind)]=kind==PanelKind::Wifi && request.link!=view_link
            ? nullptr : (request.operation==PanelOperation::Scan ? "SCANNING" : "WORKING");
    }
    impl_->wake.notify_one(); impl_->changed(kind);
}

static std::filesystem::path runtime_dir() {
    if(const char* dir=std::getenv("XDG_RUNTIME_DIR"); dir && dir[0]=='/') return dir;
    return "/run/user/"+std::to_string(geteuid());
}

static int open_keyboard_fifo(struct stat& fifo_st) {
    const auto path=runtime_dir()/"claw-sdl-keyboard.fifo";
    const int fd=open(path.c_str(),O_WRONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0) return -1;
    if(fstat(fd,&fifo_st)==0 && S_ISFIFO(fifo_st.st_mode) &&
       fifo_st.st_uid==geteuid() && (fifo_st.st_mode&0777)==0600) return fd;
    close(fd);
    return -1;
}

bool keyboard_visible() {
    const auto path=runtime_dir()/"claw-sdl-keyboard.json";
    const int fd=open(path.c_str(),O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0) return false;
    struct stat info{};
    if(fstat(fd,&info)<0 || !S_ISREG(info.st_mode) || info.st_uid!=geteuid() || (info.st_mode&0777)!=0600) {
        close(fd);
        return false;
    }
    char buffer[4096];
    ssize_t size;
    do { size=read(fd,buffer,sizeof buffer); } while(size<0 && errno==EINTR);
    close(fd);
    if(size<=0) return false;
    std::istringstream state(std::string(buffer,static_cast<std::size_t>(size)));
    int pid=0;
    bool visible=false;
    char sep;
    if(!(state>>sep) || sep!='{') return false;
    do {
        std::string key;
        if((state>>std::ws).peek()!='"' || !(state>>std::quoted(key)>>sep>>std::ws) || sep!=':') return false;
        if(key=="visible") {
            if(visible || !(state>>std::boolalpha>>visible) || !visible) return false;
        } else if(key=="pid") {
            if(pid || state.peek()<'1' || state.peek()>'9' || !(state>>pid)) return false;
        } else {
            // Skip a whole value, ignoring delimiters inside strings and containers.
            std::string nesting,ignored;
            if(state.peek()==',' || state.peek()=='}') return false;
            while(state) {
                const int c=state.peek();
                if(nesting.empty() && (c==',' || c=='}')) break;
                if(c=='"') { state>>std::quoted(ignored); continue; }
                if(c=='{' || c=='[') nesting+=c=='{' ? '}' : ']';
                if(c=='}' || c==']') {
                    if(nesting.empty() || nesting.back()!=c) return false;
                    nesting.pop_back();
                }
                state.get();
            }
        }
        if(!(state>>sep)) return false;
    } while(sep==',');
    if(sep!='}' || !visible || pid<=0 || !(state>>std::ws).eof()) return false;
    try {
        const auto proc="/proc/"+std::to_string(pid);
        const auto stats=read_file(proc+"/stat");
        const auto begin=stats.find('(');
        const auto end=stats.rfind(')');
        if(end==std::string::npos || begin>=end) return false;
        const auto comm=stats.substr(begin+1,end-begin-1);
        if(comm!="wvkbd-claw" && comm!="claw-keyboard") return false;
        std::istringstream fields(stats.substr(end+1));
        char status;
        if(!(fields>>status) || status=='Z' || status=='X' || status=='x') return false;

        struct stat fifo_st{};
        const int writer=open_keyboard_fifo(fifo_st);
        if(writer<0) return false;
        close(writer);
        DIR* dir=opendir((proc+"/fd").c_str());
        if(!dir) return false;
        bool live=false;
        while(const auto* entry=readdir(dir)) {
            if(entry->d_name[0]=='.') continue;
            struct stat fd_st{};
            if(fstatat(dirfd(dir),entry->d_name,&fd_st,0)==0 &&
               fd_st.st_dev==fifo_st.st_dev && fd_st.st_ino==fifo_st.st_ino) {
                live=true;
                break;
            }
        }
        closedir(dir);
        return live;
    } catch(const std::exception&) { return false; }
}
void keyboard_command(const std::string& command) {
    static const std::vector<std::string> valid={"left","right","up","down","accept","back","next-layer","show","hide","toggle"};
    if(std::find(valid.begin(),valid.end(),command)==valid.end()) return;
    const std::string line=command+'\n';
    struct stat fifo_st{};
    const int fd=open_keyboard_fifo(fifo_st);
    if(fd<0) return;
    sigset_t blocked,previous; sigemptyset(&blocked); sigaddset(&blocked,SIGPIPE);
    pthread_sigmask(SIG_BLOCK,&blocked,&previous);
    sigset_t already_pending; sigemptyset(&already_pending);
    const bool had_pending=sigpending(&already_pending)==0 && sigismember(&already_pending,SIGPIPE)==1;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
    std::size_t sent=0;
    while(sent<line.size() && std::chrono::steady_clock::now()<deadline) {
        const auto n=write(fd,line.data()+sent,line.size()-sent);
        if(n>0) { sent+=static_cast<std::size_t>(n); continue; }
        if(n==0) break;
        if(errno==EINTR) continue;
        if(errno==EAGAIN || errno==EWOULDBLOCK) {
            const auto left=deadline-std::chrono::steady_clock::now();
            const auto ms=std::chrono::ceil<std::chrono::milliseconds>(left).count();
            if(ms<=0) break;
            pollfd pfd{fd,POLLOUT,0};
            const int ready=poll(&pfd,1,static_cast<int>(ms));
            if(ready>0 || (ready<0 && errno==EINTR)) continue;
        } else if(errno==EPIPE && !had_pending) {
            const timespec timeout{0,0};
            int rc;
            do { rc=sigtimedwait(&blocked,nullptr,&timeout); } while(rc<0 && errno==EINTR);
        }
        break;
    }
    pthread_sigmask(SIG_SETMASK,&previous,nullptr); close(fd);
}
void keyboard_action(const std::string& command) { keyboard_command(command); }

namespace {
constexpr const char* home_files[]={"home.seq","sdl-home.seq"};
}

HomeWatcher::HomeStamp HomeWatcher::read_home_stamp(int dir_fd,const std::filesystem::path& path) {
    int fd;
    do { fd=openat(dir_fd,path.c_str(),O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC); } while(fd<0 && errno==EINTR);
    if(fd<0) return {};
    struct stat info{};
    char text[64];
    int result;
    do { result=fstat(fd,&info); } while(result<0 && errno==EINTR);
    ssize_t n=-1;
    if(result==0 && S_ISREG(info.st_mode)) {
        do { n=read(fd,text,sizeof text); } while(n<0 && errno==EINTR);
    }
    close(fd);
    if(n<0) return {};
    return {true,info.st_dev,info.st_ino,info.st_mtim.tv_sec,info.st_mtim.tv_nsec,
            info.st_ctim.tv_sec,info.st_ctim.tv_nsec,std::string(text,static_cast<std::size_t>(n))};
}

HomeWatcher::HomeWatcher(const std::filesystem::path& directory, std::function<void()> notify)
    :directory_(std::filesystem::absolute(directory)),notify_(std::move(notify)) {
    if(!directory_.has_filename()) directory_=directory_.parent_path();
    dir_fd_=open(directory_.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if(dir_fd_>=0)
        for(int i=0;i<2;++i) last_stamp_[i]=read_home_stamp(dir_fd_,home_files[i]);
    rebind(false);
    if(dir_fd_>=0)
        for(int i=0;i<2;++i) check_stamp(i);
}

bool HomeWatcher::watch_ancestors() {
    bool incomplete=false;
    for(const auto& a:ancestors_)
        if(a.wd!=wd_) inotify_rm_watch(watcher_,a.wd);
    ancestors_.clear();
    constexpr auto mask=IN_CREATE|IN_MOVED_TO|IN_DELETE|IN_MOVED_FROM|IN_MOVE_SELF|
                        IN_DELETE_SELF|IN_ATTRIB|IN_ONLYDIR|IN_MASK_ADD;
    auto parent=directory_.root_path();
    const auto relative=directory_.relative_path();
    std::list<std::filesystem::path> pending(relative.begin(),relative.end());
    unsigned links=0;
    while(!pending.empty()) {
        const auto name=pending.front();
        pending.pop_front();
        if(name.empty() || name==".") continue;
        if(name=="..") { parent=parent.parent_path(); continue; }

        // inotify returns the same descriptor for aliases of the same inode.
        const int wd=inotify_add_watch(watcher_,parent.c_str(),mask);
        if(wd>=0) {
            auto it=std::find_if(ancestors_.begin(),ancestors_.end(),
                                 [wd](const AncestorWatch& a){ return a.wd==wd; });
            if(it==ancestors_.end()) ancestors_.push_back({wd,{name.string()}});
            else it->children.push_back(name.string());
        } else incomplete=true;
        const auto path=parent/name;
        struct stat info{};
        if(lstat(path.c_str(),&info)<0) {
            if(errno!=ENOENT && errno!=ENOTDIR && errno!=ELOOP && errno!=ENAMETOOLONG) incomplete=true;
            break;
        }
        if(!S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode)) break;
        if(!S_ISLNK(info.st_mode)) { parent=path; continue; }
        if(++links>40) break;
        std::error_code ec;
        const auto link=std::filesystem::read_symlink(path,ec);
        if(ec) { incomplete=true; break; }
        if(link.is_absolute()) parent=link.root_path();
        const auto parts=link.relative_path();
        pending.insert(pending.begin(),parts.begin(),parts.end());
    }
    return !incomplete;
}

void HomeWatcher::watch_target(bool force_wd) {
    const int next=open(directory_.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    const int open_error=errno;
    struct stat current{},previous{};
    const auto shared=std::find_if(ancestors_.begin(),ancestors_.end(),
                                   [this](const AncestorWatch& a){ return a.wd==wd_; });
    if(!force_wd && next>=0 && wd_>=0 && fstat(next,&current)==0 && fstat(dir_fd_,&previous)==0 &&
       previous.st_dev==current.st_dev && previous.st_ino==current.st_ino) {
        close(next);
        return;
    } else {
        if(wd_>=0 && shared==ancestors_.end()) inotify_rm_watch(watcher_,wd_);
        if(dir_fd_>=0) close(dir_fd_);
        dir_fd_=next;
        wd_=-1;
    }
    if(dir_fd_<0) { errno=open_error; return; }
    const auto path="/proc/self/fd/"+std::to_string(dir_fd_);
    // Preserve the ancestor mask when the target is also a link's parent.
    constexpr auto mask=IN_MOVED_TO|IN_CLOSE_WRITE|IN_CREATE|IN_DELETE|IN_MOVED_FROM|
                        IN_DELETE_SELF|IN_MOVE_SELF|IN_MASK_ADD;
    wd_=inotify_add_watch(watcher_,path.c_str(),mask);
    if(wd_<0 && (errno==ENOENT || errno==ENOTDIR))
        wd_=inotify_add_watch(watcher_,directory_.c_str(),mask);
}

bool HomeWatcher::binding_matches() const {
    struct stat path{},pinned{};
    if(stat(directory_.c_str(),&path)<0)
        return dir_fd_<0 && (errno==ENOENT || errno==ENOTDIR);
    return dir_fd_>=0 && wd_>=0 && fstat(dir_fd_,&pinned)==0 &&
           path.st_dev==pinned.st_dev && path.st_ino==pinned.st_ino;
}

void HomeWatcher::rebind(bool force_wd) {
    if(watcher_<0) watcher_=inotify_init1(IN_CLOEXEC|IN_NONBLOCK);
    if(watcher_<0) {
        // Follow directory replacements while the timer polls the stamps.
        if(dir_fd_>=0) close(dir_fd_);
        dir_fd_=open(directory_.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    }
    bool target_open_transient=false, ancestors_ready=false, matched=false;
    for(int attempt=0;watcher_>=0 && attempt<4;++attempt) {
        ancestors_ready=watch_ancestors();
        watch_target(force_wd);
        target_open_transient=dir_fd_<0 && errno!=ENOENT && errno!=ENOTDIR &&
                              errno!=ELOOP && errno!=ENAMETOOLONG;
        matched=binding_matches();
        if(matched) break;
    }
    if(matched && ancestors_ready && !target_open_transient && (wd_>=0 || (dir_fd_<0 && !ancestors_.empty()))) {
        if(retry_timer_>=0) { close(retry_timer_); retry_timer_=-1; }
        return;
    }
    if(retry_timer_>=0) return;
    retry_timer_=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK|TFD_CLOEXEC);
    const itimerspec retry{{1,0},{1,0}};
    if(retry_timer_>=0 && timerfd_settime(retry_timer_,0,&retry,nullptr)==0) return;
    if(retry_timer_>=0) { close(retry_timer_); retry_timer_=-1; }
}

HomeWatcher::~HomeWatcher() {
    if (retry_timer_>=0) close(retry_timer_);
    if (watcher_>=0) close(watcher_);
    if (dir_fd_>=0) close(dir_fd_);
}

void HomeWatcher::dispatch() {
    if(watcher_<0 && retry_timer_<0) return;
    bool check[2]{}, need_rebind=false, force_wd=false;
    if(retry_timer_>=0) {
        std::uint64_t expirations;
        while(read(retry_timer_,&expirations,sizeof expirations)<0 && errno==EINTR) {}
        need_rebind=true;
    }
    alignas(inotify_event) char buffer[4096];
    ssize_t size;
    while(watcher_>=0 && (size=read(watcher_,buffer,sizeof buffer))>0) {
        for(ssize_t offset=0;offset<size;) {
            const auto* event=reinterpret_cast<const inotify_event*>(buffer+offset);
            offset+=sizeof(inotify_event)+event->len;
            if(event->mask & IN_Q_OVERFLOW) { need_rebind=force_wd=true; continue; }
            for(const auto& a:ancestors_) {
                if(event->wd!=a.wd) continue;
                if((event->mask & (IN_IGNORED|IN_DELETE_SELF|IN_MOVE_SELF)) ||
                   (!event->len && (event->mask & IN_ATTRIB)) ||
                   (event->len && std::find(a.children.begin(),a.children.end(),event->name)!=a.children.end()))
                    need_rebind=true;
            }
            if(event->wd!=wd_) continue;
            if(event->mask & IN_IGNORED) wd_=-1;
            if(event->mask & (IN_IGNORED|IN_DELETE_SELF|IN_MOVE_SELF)) need_rebind=true;
            if(!event->len || (event->mask & IN_ISDIR)) continue;
            for(int i=0;i<2;++i) {
                if(std::strcmp(event->name,home_files[i])!=0) continue;
                // Invalidate even if the same inode was relinked within one clock tick.
                if(event->mask & (IN_DELETE|IN_MOVED_FROM)) last_stamp_[i]={};
                if(event->mask & (IN_CREATE|IN_MOVED_TO|IN_CLOSE_WRITE)) check[i]=true;
            }
        }
    }
    if(need_rebind || !binding_matches()) {
        rebind(force_wd);
        check[0]=check[1]=true;
    }
    if(dir_fd_<0) { last_stamp_[0]={}; last_stamp_[1]={}; return; }
    for(int i=0;i<2;++i)
        if(check[i]) check_stamp(i);
}

void HomeWatcher::check_stamp(int i) {
    auto stamp=read_home_stamp(dir_fd_,home_files[i]);
    if(!stamp.exists) { last_stamp_[i]={}; return; }
    if(stamp==last_stamp_[i]) return;
    last_stamp_[i]=std::move(stamp);
    notify_();
}

ExitWatcher::ExitWatcher(int pid, std::function<void()> notify):notify_(std::move(notify)) {
#ifdef SYS_pidfd_open
    pidfd_=static_cast<int>(syscall(SYS_pidfd_open,pid,0));  // -1: the caller falls back to polling
#else
    (void)pid;  // pidfd_ defaults to -1 on older headers.
#endif
}

ExitWatcher::~ExitWatcher() {
    if (pidfd_>=0) close(pidfd_);
}

void ExitWatcher::dispatch() {
    if (pidfd_<0 || fired_) return;
    fired_=true;
    notify_();
}

static std::vector<std::string> launch_arguments(const std::string& root, const std::string& command, const std::string& workdir, bool game, const std::string& steam_id, const std::string& game_file) {
    std::vector<std::string> values={root+"/services/build/claw-launch","--command",command,"--workdir",workdir};
    if (game) values.push_back("--game");
    if (!steam_id.empty()) { values.push_back("--steam-app-id"); values.push_back(steam_id); }
    if (!game_file.empty()) { values.push_back("--game-file"); values.push_back(game_file); }
    return values;
}

void check_workdir(const std::string& workdir) {
    struct stat info{};
    if(workdir.empty() || stat(workdir.c_str(),&info)<0 || !S_ISDIR(info.st_mode) ||
       access(workdir.c_str(),X_OK)<0)
        throw std::runtime_error("Working directory unavailable: "+workdir);
}

static bool bind_null_stdin() {
    const int input=open("/dev/null",O_RDONLY|O_CLOEXEC);
    if(input<0) return false;
    const int result=input==STDIN_FILENO ? fcntl(input,F_SETFD,0) : dup2(input,STDIN_FILENO);
    const int error=errno;
    if(input!=STDIN_FILENO || result<0) close(input);
    if(result<0) errno=error;
    return result>=0;
}

namespace {
struct LaunchRestore {
    std::lock_guard<std::mutex> hold{stdio_mutex};
    int input=-1, cwd=-1, input_flags=0;
    bool stdin_was_closed=false;

    bool save(bool save_cwd) {
        input=fcntl(STDIN_FILENO,F_DUPFD_CLOEXEC,3);
        if(input<0) {
            if(errno!=EBADF) return false;
            stdin_was_closed=true;
        } else {
            input_flags=fcntl(STDIN_FILENO,F_GETFD);
            if(input_flags<0) return false;
        }
        if(!save_cwd) return true;
        cwd=open(".",O_PATH|O_DIRECTORY|O_CLOEXEC);
        // Keep the saved directory out of the slot bind_null_stdin replaces.
        if(cwd==STDIN_FILENO) cwd=fcntl(cwd,F_DUPFD_CLOEXEC,3);
        return cwd>=0;
    }
    ~LaunchRestore() {
        const int error=errno;
        if(cwd>=0) {
            while(fchdir(cwd)<0 && errno==EINTR) {}
            close(cwd);
        }
        if(stdin_was_closed) close(STDIN_FILENO);
        else if(input>=0 && input_flags>=0) {
            while(dup2(input,STDIN_FILENO)<0 && errno==EINTR) {}
            if(input_flags) fcntl(STDIN_FILENO,F_SETFD,input_flags);
        }
        if(input>=0) close(input);
        errno=error;
    }
};

void launch_error(const char* path) {
    const int error=errno;
    std::perror(path);
    errno=error;
}
}

void exec_game(const std::string& command, const std::string& workdir) {
    LaunchRestore restore;
    if(!restore.save(true)) return;
    if (chdir(workdir.c_str())<0) {
        launch_error(workdir.c_str());
        return;
    }
    if(!bind_null_stdin()) { launch_error("/dev/null"); return; }
    execl("/bin/sh","sh","-c",command.c_str(),static_cast<char*>(nullptr));  // returns only on failure
}

void exec_app_wait(const std::string& waiter, int child) {
    const std::string pid=std::to_string(child);
    execl(waiter.c_str(),"claw-app-wait",pid.c_str(),static_cast<char*>(nullptr));  // returns only on failure
}

void exec_launch(const std::string& root, const std::string& command, const std::string& workdir, bool game, const std::string& steam_id, const std::string& game_file) {
    auto values=launch_arguments(root,command,workdir,game,steam_id,game_file);
    std::vector<char*> argv;
    for (auto& value : values) argv.push_back(value.data());
    argv.push_back(nullptr);
    LaunchRestore restore;
    if(!restore.save(false)) return;
    if(!bind_null_stdin()) { launch_error("/dev/null"); return; }
    execv(argv[0],argv.data());  // returns only on failure
}

int launch_child(const std::string& root, const std::string& command, const std::string& workdir, bool game, const std::string& steam_id, const std::string& game_file) {
    detached_reaper().sweep();
    std::lock_guard<std::mutex> hold(stdio_mutex);
    check_workdir(workdir);
    auto values=launch_arguments(root,command,workdir,game,steam_id,game_file);
    std::vector<char*> argv;
    for (auto& value : values) argv.push_back(value.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    pid_t child=0;
    int result=posix_spawn_file_actions_init(&actions);
    if(!result) {
        result=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
        if(!result) result=posix_spawn(&child,argv[0],&actions,nullptr,argv.data(),environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    if (result) throw std::runtime_error(std::string("Launch failed: ")+std::strerror(result));
    return child;
}

bool child_finished(int pid, int& status) {
    detached_reaper().sweep();
    int wait_status=0;
    pid_t result;
    do { result=waitpid(pid,&wait_status,WNOHANG); } while(result<0 && errno==EINTR);
    if (result==0) return false;
    if (result<0) { if(errno!=ECHILD) return false; status=1; return true; }
    if(!WIFEXITED(wait_status) && !WIFSIGNALED(wait_status)) return false;
    status=WIFEXITED(wait_status)?WEXITSTATUS(wait_status):128+WTERMSIG(wait_status);
    return true;
}

int request_power(bool reboot) {
    detached_reaper().sweep();
    std::lock_guard<std::mutex> hold(stdio_mutex);
    char* argv[]={const_cast<char*>("sudo"),const_cast<char*>("-n"),
                  const_cast<char*>(reboot?"/usr/bin/reboot":"/usr/bin/poweroff"),nullptr};
    pid_t child=0;
    char path[]="PATH=/sbin:/usr/sbin:/bin:/usr/bin",locale[]="LC_ALL=C";
    char* env[]={path,locale,nullptr};
    posix_spawn_file_actions_t actions;
    int result=posix_spawn_file_actions_init(&actions);
    if(!result) {
        result=posix_spawn_file_actions_addopen(&actions,STDIN_FILENO,"/dev/null",O_RDONLY,0);
        if(!result) result=posix_spawn(&child,"/usr/local/bin/sudo",&actions,nullptr,argv,env);
        posix_spawn_file_actions_destroy(&actions);
    }
    if (result) throw std::runtime_error(std::string("Power action failed: ")+std::strerror(result));
    return child;
}

void save_diagnostics(const std::filesystem::path& path, uint64_t frames, bool visible, const std::string& page, bool app, bool game) {
    std::ostringstream out;
    out << "{\"pid\":" << getpid() << ",\"frames\":" << frames << ",\"visible\":" << (visible?"true":"false") << ",\"page\":" << json_escape(page) << ",\"app\":" << (app?"true":"false") << ",\"game\":" << (game?"true":"false") << "}\n";
    if (!out) return;
    const auto data=out.str();
    auto temporary=path.string()+".tmp.XXXXXX";
    const int fd=mkostemp(temporary.data(),O_CLOEXEC);
    if (fd<0) return;
    std::size_t written=0;
    while (written<data.size()) {
        const auto count=write(fd,data.data()+written,data.size()-written);
        if (count<0 && errno==EINTR) continue;
        if (count<=0) break;
        written+=static_cast<std::size_t>(count);
    }
    if (close(fd)<0 || written!=data.size() || rename(temporary.c_str(),path.c_str())<0)
        unlink(temporary.c_str());
}
} // namespace claw
