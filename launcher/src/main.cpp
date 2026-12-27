#include "pads.hpp"
#include "view.hpp"
#include "window.hpp"
#include <xkbcommon/xkbcommon-keysyms.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {
using namespace claw;
std::atomic<bool> stop_requested{false},app_raised{false};
const std::filesystem::path state_dir=[] {
    const char* home=std::getenv("HOME");
    return std::filesystem::path(home && *home?home:"/home/claw")/".local/state/claw";
}();
const auto resume_path=state_dir/"sdl-launcher.resume";
const auto diagnostics_path=state_dir/"sdl-launcher.json";
int stop_pipe[2]{-1,-1};
void terminate_signal(int) {
    stop_requested.store(true);
    if(stop_pipe[1]>=0) { const char wake=1; (void)!write(stop_pipe[1],&wake,1); }
}
void app_raised_signal(int) {
    app_raised.store(true);
    if(stop_pipe[1]>=0) { const char wake=2; (void)!write(stop_pipe[1],&wake,1); }
}
// SIGTERM/SIGINT (stop) and SIGUSR1 (app raised) only write a byte to stop_pipe, which
// the event loop polls with everything else, so the idle loop sleeps without any timer.
double seconds() { timespec now{}; clock_gettime(CLOCK_MONOTONIC,&now); return now.tv_sec+now.tv_nsec/1e9; }
std::string page_name(Page page) {
    switch(page) { case Page::Home:return "home"; case Page::Games:return "games";
        case Page::Power:return "power"; case Page::Error:return "error";
        case Page::Wifi:return "wifi"; case Page::Bluetooth:return "bluetooth"; case Page::Cast:return "screencast";
        case Page::Lanes:return "lanevertex"; case Page::Ai:return "ai"; case Page::Browser:return "browser"; }
    return "home";
}
struct Options {
    std::string root="/opt/claw-sdl-launcher", renderer, capture, page="home", control;
    bool safe=false, self_test=false;
    double exit_after=0;
    int canvas_width=1920,canvas_height=1200;
};
Options options(int argc,char** argv) {
    Options result;
    for(int i=1;i<argc;++i) {
        const std::string argument=argv[i];
        auto value=[&] { if(i+1>=argc) throw std::runtime_error("Missing value for "+argument); return std::string(argv[++i]); };
        if(argument=="--root") result.root=value();
        else if(argument=="--renderer") result.renderer=value();
        else if(argument=="--capture") result.capture=value();
        else if(argument=="--page") result.page=value();
        else if(argument=="--safe") result.safe=true;
        else if(argument=="--self-test") result.self_test=true;
        else if(argument=="--exit-after") result.exit_after=std::stod(value());
        else if(argument=="--test-control") result.control=value();
        else if(argument=="--canvas") {
            std::istringstream size(value()); char separator=0,extra=0;
            if(!(size>>result.canvas_width>>separator>>result.canvas_height) || separator!='x' || size>>extra ||
               result.canvas_width<640 || result.canvas_width>7680 || result.canvas_height<360 || result.canvas_height>4320)
                throw std::runtime_error("Invalid canvas size");
        }
        else if(argument=="--help") {
            std::cout<<"claw-launcher [--root PATH] [--safe] [--renderer NAME]\n"
                <<"              [--self-test] [--capture PATH --page home|games|ai|browser|power|wifi|bluetooth|screencast|lanevertex|wifi-edit]\n"
                <<"              [--exit-after SECONDS] [--test-control FIFO]\n";
            std::cout<<"              [--canvas WIDTHxHEIGHT for hidden captures]\n";
            std::exit(0);
        } else throw std::runtime_error("Unknown argument: "+argument);
    }
    if(result.page!="home" && result.page!="games" && result.page!="ai" && result.page!="browser" && result.page!="power" && result.page!="wifi" &&
       result.page!="bluetooth" && result.page!="screencast" && result.page!="lanevertex" && result.page!="wifi-edit")
        throw std::runtime_error("Invalid page");
    if(!std::isfinite(result.exit_after) || result.exit_after<0) throw std::runtime_error("Invalid exit time");
    if(result.self_test || !result.capture.empty() || !result.control.empty()) result.safe=true;
    return result;
}
std::string shell_quote(const std::string& value) {
    std::string result="'";
    for(char c:value) result+=c=='\''?"'\\''":std::string(1,c);
    return result+"'";
}
// Only direct Steam invocations need runtime tracking. A wrapper may also
// take a Steam URI, but its own lifetime still represents the game.
bool steam_launch(std::string& command,std::string& app_id) {
    const auto parsed=parse_steam_command(command);
    if(!parsed.direct) return false;
    if(!parsed.id.empty()) app_id=parsed.id;
    if(!parsed.bare_uri.empty()) command.replace(parsed.offset,parsed.length,"steam "+shell_quote(parsed.bare_uri));
    return true;
}
bool child_alive(pid_t pid) {
    if(pid<=0) return false;
    siginfo_t info{};
    int result;
    do { result=waitid(P_PID,static_cast<id_t>(pid),&info,WEXITED|WNOHANG|WNOWAIT); }
    while(result<0 && errno==EINTR);
    return result==0 && info.si_pid==0;
}

// The test FIFO is read by the event loop; every line becomes a Control event.
class ControlWatcher {
public:
    explicit ControlWatcher(const std::filesystem::path& path) {
        if(mkfifo(path.c_str(),0600)<0 && errno!=EEXIST) throw std::runtime_error("Could not create test FIFO");
        fd_=open(path.c_str(),O_RDONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
        if(fd_<0) throw std::runtime_error("Could not open test FIFO");
        struct stat info{};
        if(fstat(fd_,&info)<0 || !S_ISFIFO(info.st_mode) || info.st_uid!=getuid() || (info.st_mode&0777)!=0600) {
            close(fd_);
            throw std::runtime_error("Test FIFO must be owned by this user with mode 0600");
        }
    }
    ~ControlWatcher() {
        if(fd_>=0) close(fd_);
    }
    ControlWatcher(const ControlWatcher&)=delete;
    ControlWatcher& operator=(const ControlWatcher&)=delete;
    int fd() const { return fd_; }
    void read(EventQueue& queue) {
        auto emit=[&] {
            AppEvent command{EventType::Control};
            command.text.swap(buffer_);
            queue.push(std::move(command));
        };
        char bytes[1024]; ssize_t count;
        while((count=::read(fd_,bytes,sizeof bytes))>0) {
            for(ssize_t i=0;i<count;++i) {
                if(bytes[i]=='\n') {
                    if(!discard_line_) emit();
                    discard_line_=false;
                } else if(!discard_line_) {
                    if(buffer_.size()==4096) {
                        buffer_.clear();
                        discard_line_=true;
                    } else buffer_+=bytes[i];
                }
            }
        }
        if(count==0) {
            if(!discard_line_ && !buffer_.empty()) emit();
            discard_line_=false;
            // Reopen the same FIFO before closing the old reader to clear POLLHUP.
            const auto path="/proc/self/fd/"+std::to_string(fd_);
            const int next=open(path.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
            close(fd_);
            fd_=next;
            if(fd_<0) throw std::runtime_error("Could not reopen test FIFO");
        }
    }
private:
    int fd_=-1;
    bool discard_line_=false;
    std::string buffer_;
};

class Launcher {
public:
    Launcher(Window& window,Renderer& renderer,View& view,EventQueue& queue,const Options& opts)
        :window_(window),renderer_(renderer),view_(view),queue_(queue),opts_(opts),gamepads_(queue),
         games_(load_library("/home/claw/.config/claw-launcher/games")) {
        configure_canvas(); model_.game_count=games_.size(); resume(); refresh_layout();
        panel_wake_=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
        if(panel_wake_<0) throw std::runtime_error("No eventfd for panel updates");
        update_pads();
        if(!opts_.self_test && opts_.capture.empty()) {
            std::error_code error;
            std::filesystem::create_directories(state_dir,error);
            if(!error) watcher_=std::make_unique<HomeWatcher>(state_dir,[this] { queue_.push({EventType::Home}); });
        }
        if(!opts_.control.empty()) control_=std::make_unique<ControlWatcher>(opts_.control);
        if(launch_allowed()) { power_=std::make_unique<PowerWatcher>(); if(!power_->active()) power_.reset(); }
        sample(); sampled_=seconds(); next_sample_=sample_after(sampled_);
        showing_=opts_.capture.empty() && !opts_.self_test;
        focused_=opts_.self_test || !opts_.capture.empty() || window_.activated();
        synchronize_pads(focused_);
    }
    ~Launcher() {
        close_editor(); control_.reset(); watcher_.reset(); panel_service_.reset();
        if(child_>0) {
            // Stops only the observer; claw-launch leaves shared game supervisors alone.
            if(child_alive(child_)) kill(child_,SIGTERM);
            int ignored=0; const auto deadline=seconds()+2;
            while(!child_finished(child_,ignored) && seconds()<deadline) usleep(20000);
        }
        if(power_child_>0) {
            while(waitpid(power_child_,nullptr,0)<0 && errno==EINTR) {}
        }
        diagnostics(false);
        close(panel_wake_);
    }
    int run() {
        const auto started=seconds();
        prime_window();
        malloc_trim(0);  // hand the decoded atlases' freed heap back before idling
        while(!stopping()) {
            const double now=seconds();
            if(opts_.exit_after>0 && now-started>=opts_.exit_after) break;
            const bool wake_pads=visible() && launch_allowed();
            if(wake_pads!=pad_wake_wanted_) arm_pad_waker(wake_pads);
            if(child_>0 && !child_watched() && now>=next_child_) reap_child();
            if(power_child_>0 && now>=next_power_) {
                next_power_=now+.2; int status=0;
                if(child_finished(power_child_,status)) {
                    power_child_=0;
                    if(status!=0) show_error("Power action failed");
                }
            }
            if(visible()) {
                if(pads_due(now) && now>=next_pad_) {
                    pad_due_=false;
                    if(gamepads_.update(window_.activated())) rearm();
                    next_pad_=now+pad_interval(now);
                }
                if(status_visible() && now>=next_sample_) { dirty_=sample() || dirty_; sampled_=now; next_sample_=sample_after(now); }
                if(const auto action=input_.repeat(now,model_.page)) apply(*action);
                if(dirty_) render();
            }
            // Events wake the loop; only a missing stop pipe needs a bounded signal check.
            double deadline=stop_pipe[0]>=0?std::numeric_limits<double>::infinity():now+1;
            if(visible()) {
                if(status_visible()) deadline=std::min(deadline,next_sample_);
                if(pads_due(now)) deadline=std::min(deadline,next_pad_);
                if(auto repeat=input_.next_repeat()) deadline=std::min(deadline,*repeat);
            }
            if(child_>0 && !child_watched()) deadline=std::min(deadline,next_child_);
            if(power_child_>0) deadline=std::min(deadline,next_power_);
            if(opts_.exit_after>0) deadline=std::min(deadline,started+opts_.exit_after);
            const int timeout=std::isinf(deadline)?-1:
                static_cast<int>(std::clamp(std::ceil((deadline-seconds())*1000),1.0,60000.0));
            wait(queue_.empty()?timeout:0);
            AppEvent event;
            while(!stopping() && queue_.poll(event)) handle(event);
        }
        return 0;
    }
    void capture_page() {
        model_.page=opts_.page=="games"?Page::Games:(opts_.page=="power"?Page::Power:
            (opts_.page=="bluetooth"?Page::Bluetooth:(opts_.page=="screencast"?Page::Cast:
            (opts_.page=="lanevertex"?Page::Lanes:(opts_.page=="wifi" || opts_.page=="wifi-edit"?Page::Wifi:Page::Home)))));
        if(opts_.page=="ai") model_.page=Page::Ai;
        if(opts_.page=="browser") model_.page=Page::Browser;
        if(native_page()) {
            enter_panel();
            const auto until=seconds()+5;
            while(!stopping() && panel_.data.busy && seconds()<until) {
                wait(queue_.empty()?100:0);
                AppEvent event;
                while(!stopping() && queue_.poll(event)) handle(event);
            }
            if(opts_.page=="wifi-edit") edit_.begin("@other",true);
        }
        model_.power=2; refresh_layout(); render(opts_.capture);
        std::cout<<"Captured "<<page_name(model_.page)<<" to "<<opts_.capture<<'\n';
    }
    int self_test();
private:
    Window& window_; Renderer& renderer_; View& view_; EventQueue& queue_; Options opts_;
    Pads gamepads_;
    Sampler sampler_; std::vector<Game> games_; Hardware hardware_; Model model_; InputGate input_; Layout layout_;
    PanelModel panel_; PanelEdit edit_;
    std::set<int> pads_;  // the pads the launcher has taken in (SDL_OpenGamepad)
    std::unique_ptr<HomeWatcher> watcher_; std::unique_ptr<ControlWatcher> control_;
    std::unique_ptr<PanelService> panel_service_;
    // The panel worker thread reports through this eventfd; everything else is on the loop thread.
    int panel_wake_=-1;
    std::mutex panel_lock_;
    std::vector<PanelKind> panel_changes_;
    std::vector<pollfd> fds_;
    bool pad_wake_wanted_=false,pad_due_=true;
    std::unique_ptr<ExitWatcher> child_watch_;
    bool running_=true,showing_=true,focused_=true,dirty_=true,cancelled_child_=false,child_app_=false,app_raised_=false;
    bool canvas_dirty_=false;
    float canvas_width_=1920,canvas_height_=1200;
    int first_=0,panel_first_=0,child_=0,power_child_=0;
    unsigned dry_launches_=0,power_calls_=0;
    unsigned dry_panel_requests_=0,dry_keyboard_commands_=0;
    bool dry_keyboard_visible_=false;
    PanelRequest last_panel_request_;
    std::string last_keyboard_command_;
    std::uint64_t frames_=0;
    double next_sample_=0,next_child_=0,next_power_=0,next_pad_=0,last_pad_input_=0,sampled_=0;
    // Battery status: kernel power_supply events, plus a re-read on input at most every 30 s
    // in case the battery reports a new capacity without an event. Idle, nothing wakes.
    std::unique_ptr<PowerWatcher> power_;
    double sample_after(double now) const { return power_?std::numeric_limits<double>::infinity():now+30; }
    std::string error_;
    bool visible() const { return showing_ && focused_ && child_==0; }
    bool stopping() const { return !running_ || stop_requested.load(); }
    bool child_watched() const { return child_watch_ && child_watch_->fd()>=0; }
    void resume() {
        // A game or app replaced the previous launcher process; come back to it:
        // Only legacy game records use a catalog index.
        if(!launch_allowed()) return;
        std::ifstream file(resume_path); std::string first; int index=-1;
        if(file>>first && first=="home") {
            if(file>>index && index>=0 && index<6) { model_.page=Page::Home; model_.home=index; }
        } else if(first=="game") {
            Game saved;
            if(file>>std::quoted(saved.title)>>std::quoted(saved.collection)>>std::quoted(saved.file)
                   >>std::quoted(saved.command)>>std::quoted(saved.workdir)) {
                const auto match=std::find_if(games_.begin(),games_.end(),[&](const Game& game) {
                    return game.title==saved.title && game.collection==saved.collection && game.file==saved.file &&
                           game.command==saved.command && game.workdir==saved.workdir;
                });
                if(match!=games_.end()) { model_.page=Page::Games; model_.game=static_cast<int>(match-games_.begin()); }
            }
        } else if(!first.empty() && first.size()<9 && first.find_first_not_of("0123456789")==std::string::npos) {
            index=std::stoi(first);
            if(static_cast<std::size_t>(index)<games_.size()) { model_.page=Page::Games; model_.game=index; }
        }
        std::error_code error; std::filesystem::remove(resume_path,error);
    }
    // The app raised itself: stop holding the launcher's memory while it runs. This
    // process becomes claw-app-wait for the app's supervisor (still our child); the
    // session loop starts a fresh launcher on this tile when the app ends.
    void become_app_waiter() {
        if(stopping()) return;
        const auto waiter=std::filesystem::path(opts_.root)/"build"/"claw-app-wait";
        if(!std::filesystem::exists(waiter)) return;
        panel_service_.reset();  // Join the worker before exec discards its cleanup path.
        std::ofstream(resume_path)<<"home "<<model_.home<<'\n';
        save_diagnostics(diagnostics_path,frames_,false,page_name(model_.page),true);
        sigset_t mask,previous_mask;
        sigemptyset(&mask);
        for(const int number:{SIGTERM,SIGINT,SIGHUP}) sigaddset(&mask,number);
        if(sigprocmask(SIG_BLOCK,&mask,&previous_mask)==0) {
            const auto previous=std::signal(SIGUSR1,SIG_IGN);
            if(previous!=SIG_ERR) {
                if(!stopping()) exec_app_wait(waiter.string(),child_);
                std::signal(SIGUSR1,previous);  // exec failed
            }
            sigprocmask(SIG_SETMASK,&previous_mask,nullptr);
        }
        std::error_code error; std::filesystem::remove(resume_path,error);  // exec failed: keep supervising
    }
    void reap_child() {
        int status=0;
        if(child_<=0) return;
        if(!child_finished(child_,status)) { next_child_=seconds()+.2; return; }
        child_=0; child_watch_.reset();
        if(model_.page==Page::Ai) model_.page=Page::Home;
        restore();
        if(status!=0 && !cancelled_child_) show_error("App exited ("+std::to_string(status)+")");
        cancelled_child_=false;
    }
    bool status_visible() const { return !edit_.active; } // battery and controllers on every page
    bool native_page() const {
        return model_.page==Page::Wifi || model_.page==Page::Bluetooth || model_.page==Page::Cast || model_.page==Page::Lanes;
    }
    bool launch_allowed() const {
        return !opts_.safe && opts_.control.empty() && !opts_.self_test && opts_.capture.empty();
    }
    double pad_interval(double now) const {
        return controller_poll_interval(now,last_pad_input_,input_.next_repeat().has_value());
    }
    // Without wakeups (self-test, capture, no inotify) the pads are polled as before. With
    // them, a readable pad node or a /dev/input change makes the pads due; a new node is opened
    // as soon as it appears or udev makes it readable, so no hotplug polling window is needed.
    bool pad_waker_armed() const { return pad_wake_wanted_ && gamepads_.watch_fd()>=0; }
    bool pads_due(double) const { return !pad_waker_armed() || pad_due_; }
    void arm_pad_waker(bool on) {
        pad_wake_wanted_=on;
        if(on) pad_due_=true; // read whatever arrived while nothing watched
    }
    void recent_pad_input(double now) {
        last_pad_input_=now; next_pad_=std::min(next_pad_,now+.008);
    }
    void configure_canvas() {
        int width=0,height=0;
        if(!renderer_.output_size(width,height)) throw std::runtime_error("Invalid renderer size");
        canvas_width_=std::max(1920.0f,std::ceil(720.0f*width/height));
        canvas_height_=std::round(canvas_width_*height/width);
        renderer_.set_logical(static_cast<int>(canvas_width_),static_cast<int>(canvas_height_));
        canvas_dirty_=false;
    }
    void refresh_layout() {
        LayoutOptions options;
        int window_width=0,window_height=0; window_.size(window_width,window_height);
        options.editor_height=window_height>360?canvas_height_*(window_height-360)/window_height:360;
        options.manual_editor=edit_.manual; options.native_panel=native_page(); options.cast=model_.page==Page::Cast;
        options.action_count=native_page()?panel_.header_buttons():3;
        options.choices=native_page() && panel_.choice.active?panel_.data.adapters+1:0;
        options.forget_button=native_page() && panel_.kind!=PanelKind::Cast && panel_.item>=0 &&
            static_cast<std::size_t>(panel_.item)<panel_.data.items.size() && panel_.data.items[panel_.item].remembered;
        if(native_page()) {
            panel_first_=library_first(panel_.item,panel_first_,panel_.data.items.size(),visible_rows(canvas_height_));
            layout_=make_layout(canvas_width_,canvas_height_,panel_first_,panel_.data.items.size(),options);
            layout_.adapters=panel_.data.adapters;
            layout_.panel_enabled=panel_.data.enabled;
            if(panel_.item>=0 && static_cast<std::size_t>(panel_.item)<panel_.data.items.size()) {
                const auto& selected=panel_.data.items[panel_.item];
                layout_.selected_id=selected.id;
                layout_.selected_connected=selected.connected;
                layout_.choice_links=selected.links;
            }
            layout_.row_ids.reserve(layout_.rows.size());
            layout_.row_states.reserve(layout_.rows.size());
            for(std::size_t row=0;row<layout_.rows.size();++row) {
                const auto& entry=panel_.data.items[layout_.first+row];
                layout_.row_ids.push_back(entry.id);
                layout_.row_states.push_back((entry.links<<2) | (entry.remembered?2:0) | (entry.connected?1:0));
            }
        } else {
            first_=library_first(model_.game,first_,games_.size(),visible_rows(canvas_height_));
            layout_=make_layout(canvas_width_,canvas_height_,first_,games_.size(),options);
        }
        layout_.editing=edit_.active; layout_.manual=edit_.manual; model_.columns=layout_.columns;
        if(edit_.active && window_.text_input_active()) update_text_area();
    }
    void open_pad(int id) {
        if(gamepads_.connected(id)) pads_.insert(id);
    }
    void update_pads(bool drain=false) {
        gamepads_.update(drain || window_.activated(),drain);
        if(drain) queue_.discard_pad_input();
        for(const int id:gamepads_.ids()) open_pad(id);
        for(auto it=pads_.begin();it!=pads_.end();) {
            if(!gamepads_.connected(*it)) it=pads_.erase(it);
            else ++it;
        }
        last_pad_input_=seconds(); next_pad_=last_pad_input_+.008;
    }
    void rearm() {
        update_pads(true);
        synchronize_pads(visible() || opts_.self_test);
        controller_status();
    }
    std::optional<Input> pad_action(bool nintendo,PadButton button) {
        if(button==PadButton::DpadUp) return Input::Up;
        if(button==PadButton::DpadDown) return Input::Down;
        if(button==PadButton::DpadLeft) return Input::Left;
        if(button==PadButton::DpadRight) return Input::Right;
        if(button==PadButton::Guide) return Input::Home;
        if(button==PadButton::RightShoulder) return Input::Recent;
        const unsigned vendor=nintendo?0x057e:0;
        if(button==PadButton::South) return face_action(Face::South,vendor);
        if(button==PadButton::East) return face_action(Face::East,vendor);
        if(button==(nintendo?PadButton::North:PadButton::West)) return Input::Aux;
        return {};
    }
    void synchronize_pads(bool active) {
        input_.focus(active);
        if(!active) return;
        for(const int pad:pads_) {
            for(int i=0;i<static_cast<int>(PadButton::Count);++i) {
                const auto button=static_cast<PadButton>(i);
                if(gamepads_.button(pad,button)) input_.sync_button(pad,i,true);
            }
            input_.seed_axis(pad,gamepads_.axis(pad,PadAxis::LeftX),gamepads_.axis(pad,PadAxis::LeftY));
        }
        input_.finish_sync();
    }
    void controller_status() {
        hardware_.controllers.clear();
        for(const int pad:pads_) {
            const auto* identity=gamepads_.identity(pad);
            if(!identity) continue;
            std::error_code error;
            const auto sysfs=!identity->path.empty()?std::filesystem::canonical(std::filesystem::path("/sys/class/input")/
                std::filesystem::path(identity->path).filename()/"device",error):std::filesystem::path{};
            if(built_in_controller({identity->vendor,identity->product,identity->name,error?"":sysfs.string()})) continue;
            if(hardware_.controllers.size()<layout_.controllers.size())
                hardware_.controllers.push_back(identity->name.empty()?"Controller":identity->name);
        }
    }
    bool sample() {
        const auto before=hardware_;
        hardware_=sampler_.sample(); controller_status();
        return hardware_.battery!=before.battery || hardware_.controllers!=before.controllers;
    }
    void diagnostics(bool shown) {
        if(!launch_allowed()) return;
        // "app" tells the controller bridge that Browser/Terminal may need it.
        save_diagnostics(diagnostics_path,frames_,shown,page_name(model_.page),child_>0 && child_app_);
    }
    void render(const std::string& capture={}) {
        if(canvas_dirty_) configure_canvas();
        refresh_layout();
        const auto draw=[&](const PanelEdit& editor) {
            view_.draw(model_,layout_,hardware_,games_,error_,native_page()?&panel_:nullptr,&editor);
        };
        if(edit_.active && edit_.focus==EditFocus::Name && !window_.preedit().text.empty()) {
            PanelEdit preview;
            preview.active=true; preview.manual=edit_.manual; preview.focus=edit_.focus;
            preview.id=edit_.id; preview.error=edit_.error;
            preview.name=edit_.name+window_.preedit().text;
            // Preserve the password mask without copying the secret.
            for(unsigned char c:edit_.secret) if((c&0xc0)!=0x80) preview.secret+='*';
            draw(preview);
        } else draw(edit_);
        if(!capture.empty()) view_.capture(capture);
        renderer_.present(); ++frames_; dirty_=false;
        diagnostics(visible());
    }
    void prime_window() {
        // Wayland grants focus only after a buffer maps the window. Present
        // once independently of focus; InputGate remains inactive until the
        // compositor's focus event arrives.
        if(showing_) render();
    }
    void restore() {
        showing_=opts_.capture.empty(); focused_=opts_.capture.empty();
        if(!opts_.self_test && opts_.capture.empty()) { window_.show(); window_.raise(); }
        rearm();
        next_sample_=0; dirty_=true; diagnostics(true);
    }
    void show_error(const std::string& error) {
        error_=error; model_.page=Page::Error; dirty_=true;
    }
    void home() {
        close_editor(); panel_.card=0; panel_.choice=LinkChoice{};
        if(child_>0) {
            cancelled_child_=true;
            if(child_alive(child_)) kill(child_,SIGTERM);
            else reap_child();
        }
        model_.input(Input::Home);
        if(child_==0) restore();
        else { showing_=true; focused_=true; window_.show(); window_.raise(); }
        rearm();
        dirty_=true; diagnostics(child_==0);
    }
    void submit_panel(PanelRequest request) {
        if(request.kind==PanelKind::Wifi && (request.operation==PanelOperation::Refresh ||
                                             request.operation==PanelOperation::Scan))
            request.link=panel_.card;
        if(opts_.self_test) { ++dry_panel_requests_; last_panel_request_=std::move(request); return; }
        if(!launch_allowed() && request.operation!=PanelOperation::Refresh) return;
        if(!panel_service_) {
            panel_service_=std::make_unique<PanelService>(opts_.root,[this](PanelKind kind) { panel_changed(kind); });
        }
        panel_service_->submit(std::move(request),panel_.card);
        panel_.update(panel_service_->snapshot(panel_.kind,panel_.card)); dirty_=true;
    }
    void replace_panel(PanelSnapshot snapshot) {
        panel_.update(std::move(snapshot));
        if(visible() || opts_.self_test) rearm(); else input_.focus(false);
        refresh_layout(); if(visible()) dirty_=true;
    }
    void enter_panel() {
        const auto kind=model_.page==Page::Wifi?PanelKind::Wifi:(model_.page==Page::Lanes?PanelKind::Lanes:
            (model_.page==Page::Bluetooth?PanelKind::Bluetooth:PanelKind::Cast));
        PanelSnapshot snapshot; snapshot.kind=kind;
        if(panel_service_) snapshot=panel_service_->snapshot(kind,panel_.card);
        panel_.awaiting_initial=true; panel_.update(std::move(snapshot)); panel_first_=0;
        panel_.focus=panel_.data.items.empty()?PanelFocus::Back:PanelFocus::List;
        submit_panel({kind,PanelOperation::Refresh,{},{},{}});
    }
    void send_keyboard(const std::string& command) {
        if(opts_.self_test) { ++dry_keyboard_commands_; last_keyboard_command_=command; return; }
        if(launch_allowed()) keyboard_command(command);
    }
    bool keyboard_shown() const { return opts_.self_test?dry_keyboard_visible_:launch_allowed() && keyboard_visible(); }
    void update_text_area() {
        if(edit_.focus!=EditFocus::Name && edit_.focus!=EditFocus::Secret) return;
        const auto& field=edit_.focus==EditFocus::Name?layout_.edit_name:layout_.edit_secret;
        float x=0,y=0,right=0,bottom=0;
        renderer_.to_window(field.x,field.y,x,y);
        renderer_.to_window(field.x+field.w,field.y+field.h,right,bottom);
        window_.set_text_input_area({static_cast<int>(std::floor(x)),static_cast<int>(std::floor(y)),
            static_cast<int>(std::ceil(right)-std::floor(x)),static_cast<int>(std::ceil(bottom)-std::floor(y))});
    }
    void show_editor_keyboard() {
        if(edit_.focus!=EditFocus::Name && edit_.focus!=EditFocus::Secret) return;
        update_text_area(); window_.start_text_input(edit_.focus==EditFocus::Secret);
        send_keyboard("show");
    }
    void close_editor() {
        const bool active=edit_.active;
        edit_.reset();
        if(!active) return;
        send_keyboard("hide"); window_.stop_text_input();
        rearm(); refresh_layout(); dirty_=true;
    }
    void begin_editor(bool manual,int link=0) {
        if(panel_.item<0 || static_cast<std::size_t>(panel_.item)>=panel_.data.items.size()) return;
        edit_.begin(panel_.data.items[panel_.item].id,manual,panel_.kind,link);
        rearm(); refresh_layout(); show_editor_keyboard(); dirty_=true;
    }
    void edit_action(Input action) {
        if(action==Input::Accept && edit_.focus==EditFocus::Connect && !opts_.self_test && !launch_allowed()) {
            close_editor();
            return;
        }
        const auto before_focus=edit_.focus; const auto before_error=edit_.error;
        auto result=edit_.input(action);
        dirty_=dirty_ || before_focus!=edit_.focus || before_error!=edit_.error;
        if(result.show_keyboard) show_editor_keyboard();
        else if(before_focus!=edit_.focus && window_.text_input_active() &&
                (edit_.focus==EditFocus::Name || edit_.focus==EditFocus::Secret))
            window_.start_text_input(edit_.focus==EditFocus::Secret);
        if(result.request) { close_editor(); submit_panel(std::move(*result.request)); }
        else if(result.close) close_editor();
    }
    bool route_keyboard(Input action) {
        if(!keyboard_shown()) return false;
        const std::map<Input,std::string> commands{{Input::Left,"left"},{Input::Right,"right"},
            {Input::Up,"up"},{Input::Down,"down"},{Input::Accept,"accept"},{Input::Back,"hide"},{Input::Aux,"next-layer"}};
        const auto found=commands.find(action); if(found==commands.end()) return false;
        send_keyboard(found->second);
        if(action==Input::Back) {
            window_.stop_text_input();
            if(edit_.active && edit_.focus!=EditFocus::Connect) { edit_.focus=EditFocus::Connect; dirty_=true; }
            dry_keyboard_visible_=false; rearm();
        }
        return true;
    }
    void panel_action(Input action) {
        const auto before_focus=panel_.focus; const auto before_item=panel_.item; const auto before_page=model_.page;
        const auto before_choice=panel_.choice;
        if(panel_.data.items.empty()) {
            if(action==Input::Down && panel_.focus==PanelFocus::Back) action=Input::Right;
            else if(action==Input::Up && (panel_.focus==PanelFocus::Scan || panel_.focus==PanelFocus::Toggle)) {
                panel_.focus=PanelFocus::Back; dirty_=true; refresh_layout(); return;
            }
        }
        auto result=panel_.input(action);
        if(result.back && panel_.card) { // a card's network list goes back to LaneVertex
            close_editor(); panel_.card=0; model_.page=Page::Lanes; enter_panel();
        }
        else if(result.back) {
            close_editor(); model_.input(Input::Back); next_sample_=0;
            if(native_page()) enter_panel(); // LaneVertex goes back to Wi-Fi
        }
        else if(result.open_lanes) { model_.page=Page::Lanes; enter_panel(); }
        else if(result.pick_card) { model_.page=Page::Wifi; panel_.card=result.pick_card; enter_panel(); }
        else if(result.begin_secret || result.begin_manual) begin_editor(result.begin_manual,result.link);
        else if(result.request) submit_panel(std::move(*result.request));
        dirty_=dirty_ || before_focus!=panel_.focus || before_item!=panel_.item || before_page!=model_.page ||
            before_choice.active!=panel_.choice.active || before_choice.focus!=panel_.choice.focus;
        refresh_layout();
    }
    void scroll_list(int rows) {
        if(rows==0 || edit_.active || panel_.choice.active || (model_.page!=Page::Games && !native_page())) return;
        const bool game=model_.page==Page::Games;
        const int count=static_cast<int>(game?games_.size():panel_.data.items.size());
        const int capacity=visible_rows(canvas_height_);
        int& first=game?first_:panel_first_;
        const int next=std::clamp(first+rows,0,std::max(0,count-capacity));
        if(next==first) return;
        first=next;
        if(game) model_.game=std::clamp(model_.game,first,std::min(count-1,first+capacity-1));
        else { panel_.item=std::clamp(panel_.item,first,std::min(count-1,first+capacity-1)); panel_.focus=PanelFocus::List; }
        refresh_layout(); dirty_=true;
    }
    void perform(Result result,Page origin) {
        if(result.effect==Effect::None || power_child_>0 || child_>0) return;
        if(result.effect==Effect::PowerOff || result.effect==Effect::Reboot) {
            if(!launch_allowed()) { model_.page=Page::Home; return; }
            try { ++power_calls_; power_child_=request_power(result.effect==Effect::Reboot); next_power_=seconds()+.2; }
            catch(const std::exception& error) { show_error(error.what()); }
            return;
        }
        if(origin==Page::Ai && opts_.safe) return;
        if(!launch_allowed()) { ++dry_launches_; return; }
        try {
            std::string command,workdir="/home/claw"; bool game=origin==Page::Games;
            bool browser=false;
            if(game) {
                if(result.index<0 || static_cast<std::size_t>(result.index)>=games_.size()) throw std::runtime_error("Game unavailable");
                command=games_[result.index].command; workdir=games_[result.index].workdir;
            } else {
                const auto root=std::filesystem::path(opts_.root);
                std::filesystem::path helper;
                const char* terminal=nullptr;
                if(origin==Page::Ai && result.index>=0 && result.index<ai_card_count) {
                    constexpr const char* programs[ai_card_count]={"agy","codex","claude"};
                    helper=root/"services/build/claw-ai-terminal";
                    terminal=programs[result.index];
                } else if(origin==Page::Browser) {
                    helper=root/"integration/browser.sh";
                    browser=true;
                } else if(origin==Page::Power && result.index==3) {
                    helper=root/"integration/terminal.sh";
                }
                if(helper.empty()) throw std::runtime_error("App unavailable");
                if(!std::filesystem::exists(helper)) throw std::runtime_error("App helper missing");
                command=shell_quote(helper.string());
                if(terminal) command+=" "+shell_quote(terminal);
                if(browser) {
                    if(result.effect==Effect::BrowserRecent) command+=" --recent "+std::to_string(result.index);
                    else if(result.index<0) command+=" --address";
                    else command+=" --site "+std::to_string(result.index);
                }
            }
            std::string steam_id=game?games_[result.index].steam_id:"";
            const std::string game_file=game?games_[result.index].file:"";
            if(game) {
                check_workdir(workdir);
                // The game gets the whole machine: this process becomes the game's own
                // command and the session loop starts a fresh launcher when it ends, back on
                // this game. Steam can return immediately, so claw-launch follows its runtime.
                panel_service_.reset();
                const auto& entry=games_[result.index];
                std::ofstream(resume_path)<<"game\t"<<std::quoted(entry.title)<<'\t'<<std::quoted(entry.collection)
                    <<'\t'<<std::quoted(entry.file)<<'\t'<<std::quoted(entry.command)<<'\t'<<std::quoted(entry.workdir)<<'\n';
                save_diagnostics(diagnostics_path,frames_,false,"games",false,true);
                if(steam_launch(command,steam_id)) exec_launch(opts_.root,command,workdir,true,steam_id,game_file);
                else exec_game(command,workdir);
                std::error_code error; std::filesystem::remove(resume_path,error);  // exec failed: run it as a child
            }
            // Apps start below the launcher and take a moment to raise themselves; show
            // the tile that started them (touch selects and launches at once) meanwhile.
            if(!game && visible()) render();
            child_=launch_child(opts_.root,command,workdir,game,steam_id,game_file); cancelled_child_=false; next_child_=seconds()+.2;
            child_app_=!game;
            // Firefox maps below the launcher and takes the focus before Browser Home is
            // drawn; the launcher keeps covering it until browser.sh raised it (SIGUSR1).
            // The Terminal maps on top at once, so losing the focus is enough there.
            app_raised_=!game && !browser;
            child_watch_=std::make_unique<ExitWatcher>(child_,[this] { queue_.push({EventType::Child}); });
            showing_=false; focused_=false; input_.focus(false);
            // Games cover a hidden launcher. Apps start below it and raise themselves once
            // ready, so their first unstyled frames never show (no black gap either).
            if(game) window_.hide();
            diagnostics(false);
        } catch(const std::exception& error) { show_error(error.what()); }
    }
    void apply(Input action) {
        if(action==Input::Home) { home(); return; }
        if(route_keyboard(action)) return;
        if(edit_.active) { edit_action(action); return; }
        if(native_page()) { panel_action(action); return; }
        if((action==Input::Aux || action==Input::Recent) && model_.page!=Page::Browser) return;
        const auto before=model_; const auto origin=model_.page;
        const auto result=model_.input(action);
        if(before.page!=model_.page || before.home!=model_.home || before.game!=model_.game ||
            before.power!=model_.power || before.ai!=model_.ai || before.browser!=model_.browser)
            dirty_=true;
        if(before.page!=model_.page && native_page()) { panel_.card=0; enter_panel(); } // from Home: all cards
        if(before.page!=model_.page && model_.page==Page::Home) next_sample_=0;
        perform(result,origin); refresh_layout();
    }
    void touch(Hit hit) {
        if(edit_.active) {
            const auto before=edit_.focus;
            if(hit.target==Target::EditName) edit_.focus=EditFocus::Name;
            else if(hit.target==Target::EditSecret) edit_.focus=EditFocus::Secret;
            else if(hit.target==Target::EditConnect) edit_.focus=EditFocus::Connect;
            else if(hit.target==Target::EditCancel) edit_.focus=EditFocus::Cancel;
            if(before!=edit_.focus) dirty_=true;
            edit_action(Input::Accept); return;
        }
        if(native_page()) {
            if(hit.target==Target::Choice) panel_.choice.focus=hit.index;
            else if(hit.target==Target::PanelItem) { panel_.item=hit.index; panel_.focus=PanelFocus::List; }
            else if(hit.target==Target::PanelAction) panel_.focus=static_cast<PanelFocus>(hit.index);
            else if(hit.target==Target::Connect) panel_.focus=PanelFocus::Connect;
            else if(hit.target==Target::Forget) panel_.focus=PanelFocus::Forget;
            else return;
            dirty_=true;  // Selection already changed, even if a busy panel ignores Accept.
            panel_action(Input::Accept); return;
        }
        if(hit.target==Target::Home) { model_.home=hit.index; apply(Input::Accept); }
        else if(hit.target==Target::Game) { model_.game=hit.index; apply(Input::Accept); }
        else if(hit.target==Target::Ai) { model_.ai=hit.index; apply(Input::Accept); }
        else if(hit.target==Target::BrowserSite || hit.target==Target::BrowserAddress) { model_.browser=hit.index; apply(Input::Accept); }
        else if(hit.target==Target::Power) { model_.power=hit.index; apply(Input::Accept); }
        else apply(Input::Back);
        dirty_=true;
    }
    // Any thread: the panel worker's result, delivered to the loop as a Panel event.
    void panel_changed(PanelKind kind) {
        { std::lock_guard<std::mutex> hold(panel_lock_); panel_changes_.push_back(kind); }
        const std::uint64_t one=1; (void)!write(panel_wake_,&one,sizeof one);
    }
    // One poll() over every source: compositor, stop pipe, Home requests, the test FIFO,
    // panel results, the child's pidfd, and, while the menu is in front, /dev/input and the
    // pads. Whatever is ready becomes queued events; nothing else ever wakes the process.
    void wait(int timeout) {
        auto& fds=fds_; fds.clear();
        auto add=[&](int fd) { fds.push_back({fd,static_cast<short>(fd>=0?POLLIN:0),0}); return fds.size()-1; };
        const auto stop=add(stop_pipe[0]),home=add(watcher_?watcher_->fd():-1),control=add(control_?control_->fd():-1);
        const auto panel=add(panel_wake_),child=add(child_watch_?child_watch_->fd():-1);
        const auto hotplug=add(pad_waker_armed()?gamepads_.watch_fd():-1);
        // Battery events queue in the socket while hidden; restore() samples afresh anyway.
        const auto power=add(power_ && visible()?power_->fd():-1);
        const auto first_pad=fds.size();
        // A pad that is already due is read at next_pad_; until then its node is not watched.
        if(pad_waker_armed() && !pad_due_) gamepads_.poll_fds(fds);
        const auto last_pad=fds.size();
        window_.prepare(fds);
        if(!queue_.empty()) timeout=0;  // prepare() may have dispatched events into the queue
        if(poll(fds.data(),fds.size(),timeout)<0) for(auto& fd:fds) fd.revents=0;  // EINTR: a signal
        window_.dispatch(fds);
        if(fds[stop].revents) {
            char bytes[64]; (void)!read(stop_pipe[0],bytes,sizeof bytes);
            if(stop_requested.load()) queue_.push({EventType::Quit});
            if(app_raised.exchange(false)) queue_.push({EventType::AppRaised});
        }
        if(fds[home].revents) watcher_->dispatch();
        if(fds[control].revents) control_->read(queue_);
        if(fds[panel].revents) {
            std::uint64_t count=0; (void)!read(panel_wake_,&count,sizeof count);
            std::vector<PanelKind> kinds;
            { std::lock_guard<std::mutex> hold(panel_lock_); kinds.swap(panel_changes_); }
            for(const auto kind:kinds) queue_.push({EventType::Panel,static_cast<int>(kind)});
        }
        if(fds[child].revents) child_watch_->dispatch();
        if(fds[power].revents && power_->changed()) next_sample_=0;
        bool pad_ready=fds[hotplug].revents!=0;
        for(auto i=first_pad;i<last_pad;++i) pad_ready=pad_ready || fds[i].revents!=0;
        if(pad_ready) pad_due_=true;
    }
    void handle(AppEvent& event) {
        if(stopping()) return;
        if(power_ && event.type>=EventType::PadButtonDown && event.type<=EventType::MouseWheel &&
           seconds()-sampled_>=30) next_sample_=0;
        if(event.type==EventType::Quit) { running_=false; return; }
        if(event.type==EventType::Home) { home(); return; }
        if(event.type==EventType::Child) { reap_child(); return; }
        if(event.type==EventType::Control) { control_command(event.text); return; }
        if(event.type==EventType::Panel) {
            if(panel_service_ && native_page() && event.which==static_cast<int>(panel_.kind)) {
                replace_panel(panel_service_->snapshot(panel_.kind,panel_.card));
            }
            return;
        }
        if(event.type==EventType::PadAdded) {
            open_pad(event.which); controller_status();
            synchronize_pads(visible() || opts_.self_test);
            recent_pad_input(seconds());
            if(visible() && status_visible()) dirty_=true;
            return;
        }
        if(event.type==EventType::PadRemoved) {
            pads_.erase(event.which);
            synchronize_pads(visible());
            recent_pad_input(seconds());
            controller_status(); if(visible() && status_visible()) dirty_=true; return;
        }
        if(event.type==EventType::FocusLost) {
            focused_=false; input_.focus(false); dirty_=false; diagnostics(false);
            if(child_>0 && child_app_ && app_raised_ && launch_allowed()) become_app_waiter();
            return;
        }
        if(event.type==EventType::AppRaised) {
            app_raised_=true;
            if(child_>0 && child_app_ && !window_.activated() && launch_allowed()) become_app_waiter();
            return;
        }
        if(event.type==EventType::FocusGained) {
            focused_=true;
            if(child_==0 && showing_) {
                rearm(); next_sample_=0; dirty_=true; diagnostics(true);
            }
            return;
        }
        if(event.type==EventType::Text) {
            if(edit_.active && visible() && edit_.append(event.text)) dirty_=true;
            wipe_secret(event.text);
            return;
        }
        if(edit_.active && visible()) {
            if(event.type==EventType::KeyDown) {
                if(edit_.focus!=EditFocus::Name && edit_.focus!=EditFocus::Secret) return;
                if(event.key==XKB_KEY_BackSpace) {
                    if(edit_.erase()) dirty_=true;
                }
                else if(event.key==XKB_KEY_Return || event.key==XKB_KEY_KP_Enter) {
                    send_keyboard("hide"); window_.stop_text_input(); edit_.focus=EditFocus::Connect;
                    dry_keyboard_visible_=false; rearm(); dirty_=true;
                }
                return;
            }
        }
        if(event.type==EventType::Resized) {
            canvas_dirty_=true;
            if(visible() || opts_.self_test) { configure_canvas(); refresh_layout(); dirty_=true; }
            return;
        }
        if(event.type==EventType::Exposed) {
            if(visible()) dirty_=true;
            return;
        }
        Event input; input.time=seconds();
        if(event.type==EventType::PadButtonDown || event.type==EventType::PadButtonUp) {
            input.down=event.type==EventType::PadButtonDown;
            if(event.which>0 && input_.sync_button(event.which,event.code,input.down)) return;
            const auto action=pad_action(event.nintendo,static_cast<PadButton>(event.code));
            if(!action) return;
            input.action=*action; input.device=event.which;
        } else if(event.type==EventType::PadAxis) {
            if(event.code!=static_cast<int>(PadAxis::LeftX) && event.code!=static_cast<int>(PadAxis::LeftY)) return;
            if(!pads_.count(event.which)) return;
            input.source=Source::Axis; input.device=event.which;
            const bool horizontal=event.code==static_cast<int>(PadAxis::LeftX);
            input.axis_x=horizontal?event.value:event.other_axis;
            input.axis_y=horizontal?event.other_axis:event.value;
        } else if(event.type==EventType::FingerDown || event.type==EventType::FingerUp ||
                  event.type==EventType::FingerMotion || event.type==EventType::FingerCanceled) {
            // Fingers arrive normalised to the window; convert to the logical canvas.
            int width=0,height=0; window_.size(width,height);
            input.source=Source::Touch; input.finger=event.finger;
            renderer_.from_window(event.x*width,event.y*height,input.x,input.y);
            input.phase=event.type==EventType::FingerDown?FingerPhase::Down:
                (event.type==EventType::FingerMotion?FingerPhase::Move:
                    (event.type==EventType::FingerCanceled?FingerPhase::Cancel:FingerPhase::Up));
        } else if(event.type==EventType::KeyDown || event.type==EventType::KeyUp) input.source=Source::Keyboard;
        else if(event.type==EventType::MouseMotion || event.type==EventType::MouseButtonDown ||
                event.type==EventType::MouseButtonUp || event.type==EventType::MouseWheel) input.source=Source::Mouse;
        else return;
        if((visible() || opts_.self_test) && (input.source==Source::Button ||
            (input.source==Source::Axis && (std::max(std::abs(input.axis_x),std::abs(input.axis_y))>=18000 || input_.next_repeat()))))
            recent_pad_input(input.time);
        // Sample focus at both edges, including editor changes between layout refreshes.
        if(input.source==Source::Button && input.action==Input::Accept) {
            if(edit_.active) layout_.focus_id={Target::EditName,static_cast<int>(edit_.focus)};
            else if(panel_.choice.active) layout_.focus_id={Target::Choice,panel_.choice.focus};
            else if(native_page()) layout_.focus_id={Target::PanelAction,static_cast<int>(panel_.focus)};
            else if(model_.page==Page::Power) layout_.focus_id={Target::Power,model_.power};
            else if(model_.page==Page::Games) layout_.focus_id={Target::Game,model_.game};
            else if(model_.page==Page::Ai) layout_.focus_id={Target::Ai,model_.ai};
            else if(model_.page==Page::Browser) layout_.focus_id={Target::BrowserSite,model_.browser};
            else layout_.focus_id={Target::Home,model_.home};
        }
        const auto output=input_.handle(input,layout_,model_.page);
        if(visible() || opts_.self_test) {
            if(output.action) apply(*output.action);
            if(output.hit) touch(*output.hit);
            if(output.scroll) scroll_list(output.scroll);
        }
    }
    void push_button(Input action,bool down) {
        AppEvent event{down?EventType::PadButtonDown:EventType::PadButtonUp,0};
        PadButton button=PadButton::South;
        switch(action) {
            case Input::Accept:button=PadButton::South;break;
            case Input::Back:button=PadButton::East;break;
            case Input::Home:button=PadButton::Guide;break;
            case Input::Up:button=PadButton::DpadUp;break;
            case Input::Down:button=PadButton::DpadDown;break;
            case Input::Left:button=PadButton::DpadLeft;break;
            case Input::Right:button=PadButton::DpadRight;break;
            case Input::Aux:button=PadButton::West;break;
            case Input::Recent:button=PadButton::RightShoulder;break;
        }
        event.code=static_cast<int>(button);
        queue_.push(std::move(event));
    }
    void push_finger(float x,float y,FingerPhase phase,std::int64_t id=1) {
        AppEvent event{phase==FingerPhase::Down?EventType::FingerDown:
            (phase==FingerPhase::Up?EventType::FingerUp:
                (phase==FingerPhase::Cancel?EventType::FingerCanceled:EventType::FingerMotion))};
        event.finger=id; event.x=x/canvas_width_; event.y=y/canvas_height_; queue_.push(std::move(event));
    }
    void control_command(const std::string& command) {
        if(launch_allowed()) return;
        std::istringstream stream(command); std::string verb; stream>>verb;
        if(verb=="button") {
            std::string name,state; stream>>name>>state;
            const std::map<std::string,Input> actions{{"accept",Input::Accept},{"back",Input::Back},{"home",Input::Home},{"aux",Input::Aux},
                {"up",Input::Up},{"down",Input::Down},{"left",Input::Left},{"right",Input::Right}};
            const auto action=actions.find(name);
            if(action!=actions.end() && (state=="down" || state=="up")) push_button(action->second,state=="down");
        } else if(verb=="tap") {
            float x=0,y=0; if(stream>>x>>y) { push_finger(x,y,FingerPhase::Down); push_finger(x,y,FingerPhase::Up); }
        } else if(verb=="touch") {
            float x=0,y=0; std::string phase; std::int64_t id=1;
            if(stream>>x>>y>>phase) {
                stream>>id;
                if(phase=="down" || phase=="up" || phase=="move") push_finger(x,y,
                    phase=="down"?FingerPhase::Down:(phase=="up"?FingerPhase::Up:FingerPhase::Move),id);
            }
        } else if(verb=="capture") {
            std::string path; std::getline(stream>>std::ws,path);
            if(!path.empty() && visible()) { try { render(path); } catch(const std::exception& error) { std::cerr<<error.what()<<'\n'; } }
        } else if(verb=="focus") {
            int active=0; if(stream>>active) queue_.push({active?EventType::FocusGained:EventType::FocusLost});
        } else if(verb=="home") queue_.push({EventType::Home});
        else if(verb=="quit") running_=false;
    }
};

int Launcher::self_test() {
    // A hidden verification window has no compositor focus; permit only this test's
    // virtual-pad events, then restore the production background policy.
    gamepads_.allow_background(true);
    unsigned checks=0,failures=0;
    auto check=[&](bool value,const char* name) { ++checks; if(!value) { ++failures; std::cerr<<"FAIL SDL: "<<name<<'\n'; } };
    auto identical=[&](const Image& a,const Image& b) {
        return !a.empty() && a.w==b.w && a.h==b.h && a.pixels==b.pixels;
    };
    auto light_pixels=[&](const Image& pixels,const Rect& bounds) {
        unsigned count=0; if(pixels.empty()) return count;
        const float sx=pixels.w/canvas_width_,sy=pixels.h/canvas_height_;
        for(int y=static_cast<int>(bounds.y*sy);y<std::ceil((bounds.y+bounds.h)*sy) && y<pixels.h;++y)
            for(int x=static_cast<int>(bounds.x*sx);x<std::ceil((bounds.x+bounds.w)*sx) && x<pixels.w;++x) {
                std::uint8_t r=0,g=0,b=0,a=0;
                if(x>=0 && y>=0 && pixels.pixel(x,y,r,g,b,a) && (r>50 || g>50 || b>50)) ++count;
            }
        return count;
    };
    auto shade_at=[&](const Image& pixels,float x,float y) {
        std::uint8_t r=0,g=0,b=0,a=0;
        return pixels.pixel(static_cast<int>(x*pixels.w/canvas_width_),
            static_cast<int>(y*pixels.h/canvas_height_),r,g,b,a) && r==39 && g==31 && b==21;
    };
    auto preview=[&](const char* name) {
        if(!opts_.capture.empty()) view_.capture(std::filesystem::path(opts_.capture).parent_path()/(std::string(name)+".png"));
    };
    char program[]="claw-launcher",canvas_option[]="--canvas",short_canvas[]="3840x1080",wide_canvas[]="2560x1080";
    char* short_args[]={program,canvas_option,short_canvas};
    check(options(3,short_args).canvas_width==3840,"ultrawide capture aspect remains supported");
    char* wide_args[]={program,canvas_option,wide_canvas};
    check(options(3,wide_args).canvas_width==2560,"readable 21:9 capture aspect remains supported");
    {
        // Pads are read only when the loop asks (as with SDL_HINT_AUTO_UPDATE_JOYSTICKS=0):
        // a probe pad's queued press stays unread until update().
        const int probe=gamepads_.attach_virtual({0x045e,1,"Claw SDL input verification",""});
        const bool unread=probe && gamepads_.set_virtual_button(probe,PadButton::South,true) &&
            !gamepads_.button(probe,PadButton::South);
        gamepads_.detach_virtual(probe); queue_.discard_pad(probe);
        check(unread,"SDL automatic gamepad polling is disabled at startup");
    }
    showing_=true; focused_=false; input_.focus(false);
    prime_window();
    check(frames_==1,"normal startup presents before compositor focus");
    check(!visible(),"first present keeps input gated until focus");
    model_.page=Page::Games; refresh_layout();
    view_.draw(model_,layout_,hardware_,games_,"");
    auto pixels=renderer_.read_pixels();
    check(!pixels.empty(),"library pixels readable before first present");
    if(!pixels.empty()) {
        check(light_pixels(pixels,layout_.back)>20,"PNG atlas renders readable Back text");
        if(!layout_.rows.empty()) {
            const auto& row=layout_.rows.front();
            check(shade_at(pixels,row.x+2,row.y+2),"selected row uses shade without a selection bar");
            const float inset=std::max(2.0f,3*canvas_width_/pixels.w);
            check(shade_at(pixels,row.x+row.w-inset,row.y+2),"row edge uses flat fill without container outline");
        }
    }
    Hardware powered; powered.battery="100% AC";
    model_.page=Page::Home; refresh_layout();
    view_.draw(model_,layout_,powered,games_,"");
    pixels=renderer_.read_pixels();
    check(light_pixels(pixels,layout_.battery_text)>20,"Home percentage appears inside compact overlay");
    check(light_pixels(pixels,layout_.battery_bolt)>80,"AC power shows compact charging bolt"); preview("home-charging");
    const auto charged=pixels;
    powered.battery="100%"; view_.draw(model_,layout_,powered,games_,"");
    pixels=renderer_.read_pixels();
    bool stable_anchors=!charged.empty() && !pixels.empty();
    if(stable_anchors) {
        const float sx=pixels.w/canvas_width_,sy=pixels.h/canvas_height_;
        for(const auto& bounds:{layout_.battery_icon,layout_.battery_text})
            for(int y=static_cast<int>(bounds.y*sy);y<std::ceil((bounds.y+bounds.h)*sy);++y)
                for(int x=static_cast<int>(bounds.x*sx);x<std::ceil((bounds.x+bounds.w)*sx);++x) {
                    std::uint8_t r1=0,g1=0,b1=0,a1=0,r2=0,g2=0,b2=0,a2=0;
                    charged.pixel(x,y,r1,g1,b1,a1); pixels.pixel(x,y,r2,g2,b2,a2);
                    if(r1!=r2 || g1!=g2 || b1!=b2 || a1!=a2) stable_anchors=false;
                }
    }
    check(stable_anchors,"battery graphic and percentage do not move when bolt disappears");
    check(light_pixels(pixels,layout_.battery_bolt)==0,"noncharging Home leaves only bolt slot empty");
    for(const auto& state:{std::make_pair("74%","home-discharging"),std::make_pair("--","home-unavailable")}) {
        powered.battery=state.first; view_.draw(model_,layout_,powered,games_,""); pixels=renderer_.read_pixels();
        const float text_pixels=!pixels.empty()?std::max(4.0f,20*pixels.w/canvas_width_*pixels.h/canvas_height_):4;
        check(light_pixels(pixels,layout_.battery_icon)>20 && light_pixels(pixels,layout_.battery_text)>text_pixels,
            "discharging or unavailable status keeps icon and text inside overlay");
        check(light_pixels(pixels,layout_.battery_bolt)==0,"discharging or unavailable status has no charging bolt");
        preview(state.second);
    }
    powered.battery="100% AC"; powered.controllers.assign(layout_.controllers.size(),"Virtual controller");
    Hardware none;
    for(const auto page:{Page::Games,Page::Wifi,Page::Bluetooth,Page::Cast,Page::Lanes,Page::Power,Page::Error}) {
        model_.page=page;
        if(native_page()) {
            panel_=PanelModel{}; PanelSnapshot empty;
            empty.kind=page==Page::Wifi?PanelKind::Wifi:(page==Page::Cast?PanelKind::Cast:
                (page==Page::Lanes?PanelKind::Lanes:PanelKind::Bluetooth));
            panel_.update(std::move(empty));
        }
        refresh_layout(); view_.draw(model_,layout_,none,games_,"Connection failed",native_page()?&panel_:nullptr,&edit_);
        const auto without=renderer_.read_pixels();
        view_.draw(model_,layout_,powered,games_,"Connection failed",native_page()?&panel_:nullptr,&edit_);
        pixels=renderer_.read_pixels();
        const auto& first=layout_.battery; const auto& last=layout_.controllers.back();
        const Rect status{last.x,first.y,first.x+first.w-last.x,first.h};
        bool outside_status=!without.empty() && !pixels.empty() && without.w==pixels.w && without.h==pixels.h;
        const float sx=!pixels.empty()?pixels.w/canvas_width_:1,sy=!pixels.empty()?pixels.h/canvas_height_:1;
        for(int y=0;outside_status && y<pixels.h;++y) for(int x=0;x<pixels.w;++x) {
            if(x>=status.x*sx && x<(status.x+status.w)*sx && y>=status.y*sy && y<(status.y+status.h)*sy) continue;
            std::uint8_t r0=0,g0=0,b0=0,a0=0,r1=0,g1=0,b1=0,a1=0;
            without.pixel(x,y,r0,g0,b0,a0); pixels.pixel(x,y,r1,g1,b1,a1);
            if(r0!=r1 || g0!=g1 || b0!=b1) { outside_status=false; break; }
        }
        bool symbols=true; for(const auto& bounds:layout_.controllers) symbols=symbols && light_pixels(pixels,bounds)>80;
        check(light_pixels(pixels,layout_.battery_text)>20 && light_pixels(pixels,layout_.battery_bolt)>80 && symbols,
            "battery and controller status appear on every page");
        check(outside_status,"status changes only its top-right header area");
        preview(page_name(page).c_str());
    }
    model_.page=Page::Bluetooth; panel_=PanelModel{};
    PanelSnapshot empty_bluetooth; empty_bluetooth.kind=PanelKind::Bluetooth; panel_.update(empty_bluetooth);
    refresh_layout(); apply(Input::Down); check(panel_.focus==PanelFocus::Scan,"Down reaches full-height empty-panel Scan control");
    view_.draw(model_,layout_,powered,games_,"",&panel_,&edit_); preview("bluetooth-empty-selected");
    empty_bluetooth.enabled=false; empty_bluetooth.status="Bluetooth off"; panel_.update(empty_bluetooth); panel_.focus=PanelFocus::Toggle;
    refresh_layout(); view_.draw(model_,layout_,powered,games_,"",&panel_,&edit_); preview("bluetooth-disabled");
    empty_bluetooth.error="Bluetooth unavailable"; panel_.update(empty_bluetooth);
    refresh_layout(); view_.draw(model_,layout_,powered,games_,"",&panel_,&edit_); preview("bluetooth-error");
    apply(Input::Up); check(panel_.focus==PanelFocus::Back,"Up returns from empty-panel action to Back");
    next_sample_=seconds()+100; apply(Input::Back);
    check(model_.page==Page::Home && next_sample_==0,"returning Home forces fresh battery status");
    model_.page=Page::Wifi; panel_=PanelModel{}; panel_.update(PanelSnapshot{});
    edit_.begin("@other",true); refresh_layout();
    view_.draw(model_,layout_,none,games_,"",&panel_,&edit_); const auto without=renderer_.read_pixels();
    view_.draw(model_,layout_,powered,games_,"",&panel_,&edit_); pixels=renderer_.read_pixels();
    check(identical(without,pixels),"Wi-Fi editor contains no hardware status");
    float editor_bottom_x=0,editor_bottom_y=0; int window_width=0,window_height=0; window_.size(window_width,window_height);
    renderer_.to_window(layout_.edit_connect.x+layout_.edit_connect.w,
        layout_.edit_connect.y+layout_.edit_connect.h,editor_bottom_x,editor_bottom_y);
    check(editor_bottom_y<=window_height-360,"native editor controls remain above keyboard in window coordinates");
    preview("wifi-editor"); edit_.reset();
    renderer_.present(); model_.page=Page::Home;
    auto pump=[&] {
        if(gamepads_.update(window_.activated())) rearm();
        AppEvent event; while(!stopping() && queue_.poll(event)) handle(event);
    };
    auto attach=[&](unsigned vendor) {
        // A pipe-backed pad, read through the same evdev decoding as a real node.
        const int id=gamepads_.attach_virtual({vendor,1,"Claw SDL input verification",""}); pump(); open_pad(id);
        return id;
    };
    showing_=true; focused_=true; input_.focus(true); input_.synchronize_neutral(true);
    auto id=attach(0x045e); check(id!=0 && pads_.count(id),"virtual gamepad is open");
    if(!id || !pads_.count(id)) {
        gamepads_.allow_background(false);
        return 1;
    }
    int joystick=id;
    auto press=[&](PadButton button,bool down) {
        check(gamepads_.set_virtual_button(joystick,button,down),"virtual button update"); pump();
    };
    last_pad_input_=seconds()-2; next_pad_=seconds()+.016;
    check(pad_interval(seconds())==.016,"idle controller policy uses sixteen millisecond polls");
    press(PadButton::East,true); check(model_.page==Page::Home,"B press does not open");
    check(pad_interval(seconds())==.008 && next_pad_<=seconds()+.008,"controller press brings next poll within eight milliseconds");
    press(PadButton::East,false); check(model_.page==Page::Power && model_.power==2,"B release opens Cancel");
    check(power_calls_==0,"opening B cannot run power");
    press(PadButton::East,true); press(PadButton::East,false);
    check(model_.page==Page::Home,"B dismisses dialog");
    press(PadButton::South,true); check(model_.page==Page::Home,"A press waits for release");
    press(PadButton::South,false); check(model_.page==Page::Games,"A release opens Games");
    const auto back=layout_.back;
    push_finger(back.x+back.w/2,back.y+back.h/2,FingerPhase::Down);
    push_finger(back.x+back.w/2,back.y+back.h/2,FingerPhase::Up); pump();
    check(model_.page==Page::Home,"native finger events activate Back");
    const auto tile=layout_.home[0];
    push_finger(tile.x+tile.w/2,tile.y+tile.h/2,FingerPhase::Down);
    push_finger(layout_.home[1].x+10,layout_.home[1].y+10,FingerPhase::Down,2);
    push_finger(layout_.home[1].x+10,layout_.home[1].y+10,FingerPhase::Up,2); pump();
    check(model_.page==Page::Home && dry_launches_==0,"second finger is suppressed");
    push_finger(tile.x+tile.w/2,tile.y+tile.h/2,FingerPhase::Up); pump();
    check(model_.page==Page::Games,"first finger activates original tile");
    apply(Input::Back);
    const auto selection=model_.home;
    dirty_=false;
    last_pad_input_=seconds()-2; const auto idle_input_time=last_pad_input_;
    AppEvent key{EventType::KeyDown}; key.key=XKB_KEY_Return; queue_.push(key);
    key.type=EventType::KeyUp; queue_.push(key);
    AppEvent mouse{EventType::MouseButtonDown}; mouse.code=0x110; queue_.push(mouse);  // BTN_LEFT
    mouse.type=EventType::MouseButtonUp; queue_.push(mouse); pump();
    check(model_.page==Page::Home && model_.home==selection,"physical keyboard and mouse ignored");
    check(!dirty_,"ignored physical keyboard and mouse do not request frames");
    check(last_pad_input_==idle_input_time && pad_interval(seconds())==.016,"ignored keyboard and mouse leave idle polling unchanged");
    press(PadButton::South,true);
    AppEvent focus{EventType::FocusLost}; handle(focus);
    focus.type=EventType::FocusGained; handle(focus);
    check(pad_interval(seconds())==.008,"focus restoration starts fast polling before held release");
    press(PadButton::South,false);
    check(model_.page==Page::Home,"held A cannot activate after focus return");
    press(PadButton::South,true); press(PadButton::South,false);
    check(model_.page==Page::Games,"fresh A works after neutral"); apply(Input::Back);
    for(const auto face:{PadButton::South,PadButton::East}) {
        focus.type=EventType::FocusLost; handle(focus);
        check(gamepads_.set_virtual_button(joystick,face,true),"held virtual face while hidden");
        focus.type=EventType::FocusGained; handle(focus); pump();
        check(gamepads_.set_virtual_button(joystick,face,false),"face release between manual polls");
        usleep(8000); pump();
        check(model_.page==Page::Home,"unpolled held A/B at focus return is suppressed");
    }
    last_pad_input_=seconds()-2;
    gamepads_.set_virtual_axis(joystick,PadAxis::LeftX,17000); pump();
    check(model_.home==0,"native axis deadzone suppresses drift");
    check(pad_interval(seconds())==.016,"deadzone axis noise does not keep fast polling active");
    gamepads_.set_virtual_axis(joystick,PadAxis::LeftX,22000); pump();
    check(model_.home==1,"native axis moves spatial focus");
    check(pad_interval(seconds())==.008,"meaningful axis input selects fast polling");
    last_pad_input_=seconds()-2;
    check(pad_interval(seconds())==.008,"held directional repeat preserves fast polling after recent window");
    gamepads_.set_virtual_axis(joystick,PadAxis::LeftX,0); pump();
    model_.home=0;
    press(PadButton::South,true);
    press(PadButton::East,true); press(PadButton::East,false);
    check(model_.page==Page::Power && model_.power==2,"held A plus B opens Cancel");
    press(PadButton::DpadLeft,true); press(PadButton::DpadLeft,false);
    check(model_.power==2,"held input is suppressed across page transition");
    press(PadButton::South,false);
    check(model_.page==Page::Power && model_.power==2,"old A release cannot accept dialog");
    press(PadButton::East,true); press(PadButton::East,false);
    press(PadButton::East,true); press(PadButton::East,false);
    const auto quit=layout_.power[0];
    push_finger(quit.x+quit.w/2,quit.y+quit.h/2,FingerPhase::Down);
    push_finger(quit.x+quit.w/2,quit.y+quit.h/2,FingerPhase::Up); pump();
    check(power_calls_==0 && model_.page==Page::Home,"safe touch Quit never executes power");
    auto actual_games=std::move(games_); games_.assign(24,Game{});
    for(std::size_t item=0;item<games_.size();++item) games_[item].title="Touch game "+std::to_string(item+1);
    model_.game_count=games_.size(); model_.page=Page::Games; model_.game=0; first_=0; rearm(); refresh_layout();
    auto swipe=[&](int rows) {
        const auto origin=layout_.rows[rows>0?layout_.rows.size()-1:0];
        const float x=origin.x+origin.w/2,y=origin.y+origin.h/2,end=y-rows*origin.h;
        push_finger(x,y,FingerPhase::Down); push_finger(x,end,FingerPhase::Move); push_finger(x,end,FingerPhase::Up); pump();
    };
    swipe(4); swipe(4);
    check(first_==8 && model_.game>=8 && dry_launches_==0,"native library swipes reach item nine without launching");
    const int last_library_page=static_cast<int>(games_.size()-layout_.rows.size());
    swipe(7); swipe(7);
    check(first_==last_library_page,"library swipe clamps at last visible page");
    dirty_=false; swipe(7); check(first_==last_library_page && !dirty_,"endpoint swipe requests no redundant frame");
    for(int i=0;i<4;++i) swipe(-7);
    check(first_==0 && dry_launches_==0,"downward swipes clamp at library start without activation");
    const auto horizontal=layout_.rows[3];
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Down);
    push_finger(horizontal.x+180,horizontal.y+30,FingerPhase::Move);
    push_finger(horizontal.x+180,horizontal.y+30,FingerPhase::Up); pump();
    check(first_==0 && dry_launches_==0,"horizontal list drag cannot launch");
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Down);
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Cancel);
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Up); pump();
    check(dry_launches_==0,"SDL finger cancellation cannot become a tap");
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Down);
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Down,2);
    push_finger(horizontal.x+100,horizontal.y-400,FingerPhase::Move,2);
    push_finger(horizontal.x+100,horizontal.y-400,FingerPhase::Up,2);
    push_finger(horizontal.x+100,horizontal.y+30,FingerPhase::Cancel); pump();
    check(first_==0 && dry_launches_==0,"second finger cannot scroll or activate a native list");
    games_=std::move(actual_games); model_.game_count=games_.size(); model_.game=0; first_=0; model_.page=Page::Home; rearm(); refresh_layout();
    dry_launches_=0;
    if(!games_.empty()) {
        model_.page=Page::Games; refresh_layout(); const auto row=layout_.rows[0];
        push_finger(row.x+20,row.y+20,FingerPhase::Down); push_finger(row.x+20,row.y+20,FingerPhase::Up); pump();
        check(dry_launches_==1 && child_==0,"native game tap routes launch without external app");
    }
    model_.page=Page::Home; model_.home=3; rearm(); refresh_layout();
    press(PadButton::South,true); press(PadButton::South,false);
    check(model_.page==Page::Wifi && dry_panel_requests_==1,"Wi-Fi opens native page with read-only refresh");
    PanelSnapshot wifi; wifi.kind=PanelKind::Wifi;
    wifi.items={{"Saved LAN","Saved LAN","SECURE",false,true,true},{"@other","Other network","SSID / password",false,false,true}};
    PanelSnapshot long_wifi=wifi; long_wifi.items.assign(24,{"Secure network","Secure network","SECURE",false,false,true});
    panel_.update(long_wifi); panel_.item=0; panel_first_=0; panel_.focus=PanelFocus::List; rearm(); refresh_layout();
    swipe(4); swipe(4);
    check(panel_first_==8 && panel_.item>=8 && !edit_.active && dry_panel_requests_==1,
        "native network swipes reach item nine without connecting or opening password");
    const int last_network_page=static_cast<int>(panel_.data.items.size()-layout_.rows.size());
    swipe(7); swipe(7); check(panel_first_==last_network_page,"native network swipe clamps at list end");
    for(int i=0;i<4;++i) swipe(-7);
    check(panel_first_==0 && dry_panel_requests_==1,"native network swipe clamps at start without requests");
    panel_first_=0;
    panel_.update(wifi); panel_.focus=PanelFocus::List; panel_.item=0; refresh_layout();
    auto row=layout_.rows.front();
    push_finger(row.x+24,row.y+24,FingerPhase::Down); pump();
    auto reordered=wifi; std::reverse(reordered.items.begin(),reordered.items.end()); replace_panel(reordered);
    push_finger(row.x+24,row.y+24,FingerPhase::Up); pump();
    check(!edit_.active && dry_panel_requests_==1,"snapshot reorder cancels pending row touch");
    close_editor(); replace_panel(wifi); panel_.item=0; panel_.focus=PanelFocus::List;
    press(PadButton::South,true);
    replace_panel(reordered); press(PadButton::South,false);
    check(!edit_.active && dry_panel_requests_==1,"snapshot replacement cancels pending A acceptance");
    close_editor(); replace_panel(wifi); panel_.item=0; panel_.focus=PanelFocus::List; refresh_layout();
    push_finger(row.x+24,row.y+24,FingerPhase::Down); push_finger(row.x+24,row.y+24,FingerPhase::Up); pump();
    check(edit_.active && !edit_.manual,"saved connection retry prompts password through native touch");
    AppEvent typed{EventType::Text}; typed.text="pässword"; handle(typed);
    check(edit_.secret=="pässword","SDL text input reaches only active native editor");
    dry_keyboard_visible_=true;
    press(PadButton::DpadRight,true); press(PadButton::DpadRight,false);
    check(last_keyboard_command_=="right" && edit_.focus==EditFocus::Secret,"controller direction routes to visible keyboard");
    press(PadButton::West,true); press(PadButton::West,false);
    check(last_keyboard_command_=="next-layer","X routes keyboard layer action on release");
    press(PadButton::South,true); press(PadButton::South,false);
    check(last_keyboard_command_=="accept" && dry_panel_requests_==1,"A types through keyboard without submitting network");
    press(PadButton::East,true); press(PadButton::East,false);
    check(edit_.active && !dry_keyboard_visible_ && edit_.focus==EditFocus::Connect,"B hides keyboard before closing editor");
    press(PadButton::South,true); press(PadButton::South,false);
    check(!edit_.active && dry_panel_requests_==2 && last_panel_request_.secret=="pässword","explicit accept submits native connection request");
    apply(Input::Back); check(model_.page==Page::Home,"native Wi-Fi Back returns Home");
    typed.text="ignored"; handle(typed);
    check(edit_.secret.empty(),"text input outside native editor is ignored");
    for(int item=4;item<6;++item) {
        model_.home=item; press(PadButton::South,true); press(PadButton::South,false);
        check(model_.page==(item==4?Page::Bluetooth:Page::Cast),"Bluetooth and Screencast open native SDL pages");
        apply(Input::Back);
    }
    model_.page=Page::Wifi; panel_.update(wifi); panel_.focus=PanelFocus::List;
    panel_.item=static_cast<int>(panel_.data.items.size())-1; dirty_=false;
    apply(Input::Down); check(!dirty_,"native list navigation at its boundary does not request a frame");
    model_.page=Page::Home;
    gamepads_.detach_virtual(id); pump();
    model_.page=Page::Home; model_.home=0; id=attach(0x057e); check(id!=0 && pads_.count(id),"Nintendo virtual controller open");
    if(id && pads_.count(id)) {
        joystick=id; input_.focus(true); input_.synchronize_neutral(true);
        press(PadButton::East,true); press(PadButton::East,false);
        check(model_.page==Page::Games,"Nintendo physical A east accepts");
        press(PadButton::South,true); press(PadButton::South,false);
        check(model_.page==Page::Home,"Nintendo physical B south returns");
        gamepads_.detach_virtual(id); pump();
    }
    model_.page=Page::Games; dirty_=false;
    const auto quiet_pad=attach(0x045e);
    check(dirty_,"controller hotplug redraws the status on every page");
    dirty_=false; gamepads_.detach_virtual(quiet_pad); pump();
    check(dirty_,"controller removal redraws the status on every page");
    std::vector<int> external;
    for(int i=0;i<6;++i) external.push_back(attach(0x045e));
    controller_status();
    check(hardware_.controllers.size()==layout_.controllers.size(),"connection indicator caps six external pads at four symbols");
    check(external.back()!=0 && pads_.count(external.back()),"sixth external pad remains open for input");
    model_.page=Page::Home; model_.home=0; rearm(); refresh_layout();
    view_.draw(model_,layout_,hardware_,games_,"");
    if(!opts_.capture.empty()) view_.capture(opts_.capture);
    pixels=renderer_.read_pixels();
    check(!pixels.empty(),"external controller symbols can be read before present");
    if(!pixels.empty()) {
        int output_width=0,output_height=0; renderer_.output_size(output_width,output_height);
        const auto& last_tile=layout_.home.back();
        const float inset=std::max(2.0f,3*canvas_height_/output_height);
        std::uint8_t edge_r=0,edge_g=0,edge_b=0,edge_a=0;
        const bool full_height=pixels.pixel(
            static_cast<int>((last_tile.x+last_tile.w/2)*output_width/canvas_width_),
            static_cast<int>((last_tile.y+last_tile.h-inset)*output_height/canvas_height_),
            edge_r,edge_g,edge_b,edge_a);
        check(full_height && edge_r==13 && edge_g==11 && edge_b==9,"home tiles use full output height without letterbox bands");
        for(const auto& bounds:layout_.controllers)
            check(light_pixels(pixels,bounds)>80,"each of four external controller symbols is rendered");
    }
    model_.home=5; view_.draw(model_,layout_,hardware_,games_,""); pixels=renderer_.read_pixels();
    check(shade_at(pixels,layout_.home[5].x+2,layout_.home[5].y+2),"selected Screencast tile is shaded");
    preview("home-selected-cast");
    model_.page=Page::Browser;
    view_.draw(model_,layout_,hardware_,games_,"");
    pixels=renderer_.read_pixels();
    for(const auto& card:layout_.browser_sites) {
        const Rect center{card.x+card.w/2-96,card.y+card.h/2-96,192,192};
        check(light_pixels(pixels,center)>80,"each Browser card renders one visible site icon");
    }
    model_.page=Page::Home;
    const auto ai_overlay=layout_.battery_text;
    const auto launches_before=dry_launches_;
    push_finger(ai_overlay.x+10,ai_overlay.y+10,FingerPhase::Down);
    push_finger(ai_overlay.x+10,ai_overlay.y+10,FingerPhase::Up); pump();
    check(model_.page==Page::Ai && model_.home==2 && dry_launches_==launches_before && child_==0,
        "battery overlay touch opens the underlying AI menu");
    auto expected_launches=launches_before;
    for(int i=0;i<ai_card_count;++i) {
        const auto card=layout_.ai[i];
        push_finger(card.x+10,card.y+10,FingerPhase::Down);
        push_finger(card.x+10,card.y+10,FingerPhase::Up); pump();
        if(!opts_.safe) ++expected_launches;
        check(model_.page==Page::Ai && model_.ai==i && dry_launches_==expected_launches && child_==0,
            "AI card touches respect safe mode");
    }
    apply(Input::Back);
    const auto controller_overlay=layout_.controllers[2];
    push_finger(controller_overlay.x+10,controller_overlay.y+10,FingerPhase::Down);
    push_finger(controller_overlay.x+10,controller_overlay.y+10,FingerPhase::Up); pump();
    check(model_.page==Page::Ai && model_.home==2 && model_.ai==0 &&
        dry_launches_==expected_launches && child_==0,
        "controller overlay touch reopens AI with AGY selected");
    apply(Input::Back);
    model_.home=0; rearm(); refresh_layout();
    if(pads_.count(external.back())) {
        joystick=external.back();
        press(PadButton::South,true); press(PadButton::South,false);
        check(model_.page==Page::Games,"sixth pad navigates despite four-symbol indicator limit");
    }
    for(const auto pad:external) if(pad) gamepads_.detach_virtual(pad);
    pump();
    model_.page=Page::Home; render(); const auto home_bytes=view_.cache_bytes();
    check(view_.text_count()<=64 && !view_.has_artwork(),"home cache bounded and art cleared");
    check(home_bytes>=867020 && home_bytes<2000000,"shared PNG font/menu/browser/status textures remain bounded");
    model_.page=Page::Games;
    for(std::size_t i=0;i<std::min<std::size_t>(24,games_.size());++i) {
        model_.game=static_cast<int>(i); render(); check(view_.text_count()<=64,"library visible text cache bounded");
    }
    model_.page=Page::Home; render();
    check(view_.cache_bytes()==home_bytes && !view_.has_artwork(),"returning Home restores cache bytes");
    home(); check(!window_.mapped(),"self-test Home never maps hidden window");
    opts_.self_test=false; opts_.capture="/tmp/claw-capture-verification.png";
    check(!launch_allowed(),"hidden capture rejects external launch effects");
    opts_.self_test=true; opts_.capture.clear();
    panel_.update(wifi); panel_.focus=PanelFocus::List; panel_.item=0;
    int original_width=0,original_height=0;
    window_.size(original_width,original_height);
    window_.resize(1280,800); configure_canvas();
    model_.page=Page::Wifi; edit_.begin("Coordinate test",false); refresh_layout(); show_editor_keyboard();
    auto area=window_.text_input_area();
    check(std::abs(area.x-static_cast<int>(layout_.edit_secret.x*1280/canvas_width_))<=1 &&
        std::abs(area.w-static_cast<int>(layout_.edit_secret.w*1280/canvas_width_))<=2,
        "text input area converts logical coordinates to window coordinates");
    window_.resize(960,600);
    AppEvent resized{EventType::Resized};
    handle(resized); area=window_.text_input_area();
    check(std::abs(area.x-static_cast<int>(layout_.edit_secret.x*960/canvas_width_))<=1 &&
        std::abs(area.w-static_cast<int>(layout_.edit_secret.w*960/canvas_width_))<=2,
        "resizing updates the active editor text input area");
    for(const int height:{600,480}) {
        window_.resize(1920,height); configure_canvas();
        edit_.begin("@other",true); refresh_layout();
        for(const auto& bounds:{layout_.edit_name,layout_.edit_secret,layout_.edit_connect,layout_.edit_cancel,layout_.edit_error}) {
            float x=0,y=0; renderer_.to_window(bounds.x+bounds.w,bounds.y+bounds.h,x,y);
            check(bounds.y>=0 && y<=height-360+.01f,"short wide editor stays above the actual 360px keyboard");
        }
    }
    close_editor(); window_.resize(3840,1080);
    configure_canvas(); refresh_layout();
    check(canvas_width_==2560 && canvas_height_==720,"ultrawide logical canvas preserves full aspect and readable height");
    check(!layout_.rows.empty() && layout_.rows.front().h>=96 &&
        layout_.controllers.back().h>=64 && layout_.controllers.back().y+layout_.controllers.back().h<=696,
        "ultrawide native rows and controller symbols remain readable inside output");
    panel_.data.status="Ready"; panel_.data.error="Connection failed";
    view_.draw(model_,layout_,hardware_,games_,"",&panel_,&edit_);
    pixels=renderer_.read_pixels(); unsigned error_pixels=0;
    if(!pixels.empty()) {
        int output_width=0,output_height=0; renderer_.output_size(output_width,output_height);
        for(int y=static_cast<int>(608*output_height/canvas_height_);y<static_cast<int>(696*output_height/canvas_height_);++y)
            for(int x=static_cast<int>(layout_.preview.x*output_width/canvas_width_);x<static_cast<int>((layout_.preview.x+layout_.preview.w)*output_width/canvas_width_);++x) {
                std::uint8_t r=0,g=0,b=0,a=0;
                if(pixels.pixel(x,y,r,g,b,a) && r>100 && r>g+50) ++error_pixels;
            }
    }
    // The offscreen framebuffer follows every resize, so the ultrawide frame is read back too.
    check(error_pixels>20,"ultrawide native panel errors remain visible inside preview");
    window_.resize(original_width,original_height); configure_canvas(); refresh_layout();
    check(power_calls_==0 && child_==0,"self-test never starts external app or power");
    gamepads_.allow_background(false);
    std::cout<<checks<<" SDL checks, "<<failures<<" failures, renderer "<<renderer_.name()<<'\n';
    return failures?1:0;
}
} // namespace

int main(int argc,char** argv) {
    try {
        const auto opts=options(argc,argv);  // --renderer is accepted and ignored: always GLES2
        prctl(PR_SET_NAME,"claw-launcher",0,0,0);
        if(pipe2(stop_pipe,O_CLOEXEC|O_NONBLOCK)<0) stop_pipe[0]=stop_pipe[1]=-1;
        std::signal(SIGTERM,terminate_signal); std::signal(SIGINT,terminate_signal);
        std::signal(SIGUSR1,app_raised_signal);
        setenv("CLAW_LAUNCHER_PID",std::to_string(getpid()).c_str(),1);  // for browser.sh
        // Hidden verification windows (self-test, capture) never connect to the compositor.
        const bool hidden=opts.self_test || !opts.capture.empty();
        EventQueue queue;
        Window window(queue,hidden,opts.canvas_width,opts.canvas_height);
        Renderer renderer(window);
        int result=0;
        {
            View view(renderer,opts.root);
            Launcher launcher(window,renderer,view,queue,opts);
            if(opts.self_test) result=launcher.self_test();
            else if(!opts.capture.empty()) launcher.capture_page();
            else result=launcher.run();
        }
        return result;
    } catch(const std::exception& error) {
        std::cerr<<"claw-launcher: "<<error.what()<<'\n';
        return 1;
    }
}
