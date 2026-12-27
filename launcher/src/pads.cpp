#include "pads.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <fcntl.h>
#include <linux/input.h>
#include <optional>
#include <charconv>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace claw {
namespace {
constexpr unsigned microsoft=0x045e,nintendo=0x057e;
constexpr std::size_t long_bits=sizeof(unsigned long)*8;
constexpr std::size_t buttons=static_cast<std::size_t>(PadButton::Count);
bool has(const unsigned long* bits,int bit) { return bits[bit/long_bits]>>(bit%long_bits)&1; }
std::size_t at(PadButton button) { return static_cast<std::size_t>(button); }
std::string trim(std::string value) {
    const auto first=value.find_first_not_of(' ');
    if(first==std::string::npos) return {};
    return value.substr(first,value.find_last_not_of(' ')-first+1);
}
int ioctl_retry(int fd,unsigned long req,void* arg) {
    int rc;
    do { rc=ioctl(fd,req,arg); } while(rc<0 && errno==EINTR);
    return rc;
}
// Sysfs uses kernel-sized words. Let EVIOCGBIT verify either possible layout.
bool has_sysfs_bit(const std::vector<std::uint64_t>& words,unsigned width) {
    const auto index=BTN_SOUTH/width;
    return index<words.size() && (words[words.size()-1-index] & (1ULL<<(BTN_SOUTH%width)));
}
int sysfs_gamepad(const std::string& name) {
    std::ifstream file("/sys/class/input/"+name+"/device/capabilities/key");
    std::vector<std::uint64_t> words;
    std::string word;
    while(file>>word) {
        std::uint64_t value;
        const auto end=word.data()+word.size();
        const auto result=std::from_chars(word.data(),end,value,16);
        if(result.ec!=std::errc{} || result.ptr!=end) return -1;
        words.push_back(value);
    }
    if(words.empty() || !file.eof() || file.bad()) return -1;
    return has_sysfs_bit(words,64) || has_sysfs_bit(words,32);
}
} // namespace

struct Pads::Device {
    int id=0,fd=-1,writer=-1;
    PadIdentity identity;
    bool from_node=false,needs_resync=false;
    std::chrono::steady_clock::time_point next_resync{};
    std::array<unsigned char,sizeof(input_event)> partial{};
    std::size_t partial_len=0;
    std::array<int,buttons> codes{};            // evdev key per button, -1 when absent
    std::array<bool,2> hat{};
    bool dropped=false;
    bool unfocused_backlog=false;
    bool snapshot_fresh_fd(int fresh,bool accept_presses);
    void seed_dpad(const int (&hats)[2]);
    bool retry_snapshot(int error) {
        if(error==ENOENT || error==ENODEV || error==ENXIO) return false;
        reset_state();
        needs_resync=true;
        next_resync=std::chrono::steady_clock::now()+std::chrono::milliseconds(250);
        return true;
    }
    bool reopen(bool accept_presses);
    int min[2]{-32768,-32768},max[2]{32767,32767},hat_center[2]{0,0};
    std::array<bool,buttons> down{};
    std::array<bool,buttons> key_dpad{},hat_dpad{};
    struct PendingKey { PadButton button; bool pressed; };
    std::vector<PendingKey> pending_keys;
    void key_state(PadButton button,bool pressed,bool accept_presses) {
        if(!pressed || accept_presses) key_dpad[at(button)]=pressed;
    }
    void hat_state(PadButton button,bool pressed,bool accept_presses) {
        if(!pressed || accept_presses) hat_dpad[at(button)]=pressed;
    }
    int axes[2]{0,0};
    struct PendingAxis { int value; bool accept_presses; };
    std::array<std::optional<PendingAxis>,2> pending_axes{},pending_hat{};
    int changed_axis=-1;
    void reset_state() {
        unfocused_backlog=false;
        partial_len=0;
        pending_axes={}; pending_hat={}; pending_keys.clear();
        down={}; key_dpad={}; hat_dpad={};
        axes[0]=axes[1]=0; changed_axis=-1;
    }
    void publish_axes(EventQueue& queue) {
        if(changed_axis<0) return;
        AppEvent event{EventType::PadAxis,id,changed_axis};
        event.value=axes[changed_axis];
        event.other_axis=axes[1-changed_axis];
        changed_axis=-1;
        queue.push(std::move(event));
    }
    // Default to positional evdev codes. Xbox-style drivers report physical X/Y as BTN_X/BTN_Y.
    void map(const unsigned long* keys) {
        codes.fill(-1);
        auto key=[&](PadButton button,int code) { if(!keys || has(keys,code)) codes[at(button)]=code; };
        const bool xbox=identity.vendor==microsoft || (identity.vendor==0x0db0 && identity.product==0x1901) ||
                        identity.name.find("Xbox")!=std::string::npos || identity.name.find("X-Box")!=std::string::npos;
        key(PadButton::South,BTN_SOUTH); key(PadButton::East,BTN_EAST);
        key(PadButton::West,xbox?BTN_X:BTN_WEST); key(PadButton::North,xbox?BTN_Y:BTN_NORTH);
        key(PadButton::Guide,BTN_MODE);
        key(PadButton::RightShoulder,BTN_TR);
        if(!keys || has(keys,BTN_DPAD_UP) || has(keys,BTN_DPAD_DOWN) ||
           has(keys,BTN_DPAD_LEFT) || has(keys,BTN_DPAD_RIGHT)) {
            key(PadButton::DpadUp,BTN_DPAD_UP); key(PadButton::DpadDown,BTN_DPAD_DOWN);
            key(PadButton::DpadLeft,BTN_DPAD_LEFT); key(PadButton::DpadRight,BTN_DPAD_RIGHT);
        } else if(!hat[0] && !hat[1] && has(keys,BTN_TRIGGER_HAPPY1) && has(keys,BTN_TRIGGER_HAPPY2) &&
                  has(keys,BTN_TRIGGER_HAPPY3) && has(keys,BTN_TRIGGER_HAPPY4)) {
            // xpad with dpad_to_buttons: left, right, up, down.
            key(PadButton::DpadLeft,BTN_TRIGGER_HAPPY1); key(PadButton::DpadRight,BTN_TRIGGER_HAPPY2);
            key(PadButton::DpadUp,BTN_TRIGGER_HAPPY3); key(PadButton::DpadDown,BTN_TRIGGER_HAPPY4);
        }
    }
    // SDL's AxisCorrect without its optional deadzones: the absinfo range spread over the
    // signed 16-bit range.
    int scale(int axis,int value) const {
        if(min[axis]==max[axis]) return std::clamp(value,-32768,32767);
        const double minimum=static_cast<double>(min[axis]);
        const double factor=65535.0/(static_cast<double>(max[axis])-minimum);
        const double scaled=std::floor((static_cast<double>(value)-minimum)*factor-32768+.5);
        return static_cast<int>(std::clamp(scaled,-32768.0,32767.0));
    }
};

Pads::Pads(EventQueue& queue,std::filesystem::path directory):queue_(queue),directory_(std::move(directory)) {
    scan(background_);
}
Pads::~Pads() {
    for(auto& item:devices_) { close(item.second->fd); if(item.second->writer>=0) close(item.second->writer); }
    if(watch_>=0) close(watch_);
}
int Pads::watch_fd() const {
    if(retry_scan_) return -1;
    for(const auto& item:devices_) if(item.second->needs_resync) return -1;
    return watch_;
}
void Pads::retry_scan_on_error(int error) {
    if(error==EMFILE || error==ENFILE || error==ENOMEM || error==EAGAIN || error==EBUSY || error==EINTR) {
        retry_scan_=true;
        next_scan_=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    }
}
void Pads::scan(bool accept_presses) {
    retry_scan_=false;
    if(watch_<0) {
        watch_=inotify_init1(IN_CLOEXEC|IN_NONBLOCK);
        constexpr auto mask=IN_CREATE|IN_DELETE|IN_ATTRIB|IN_MOVED_TO|IN_MOVED_FROM|IN_DELETE_SELF|IN_MOVE_SELF;
        if(watch_>=0 && inotify_add_watch(watch_,directory_.c_str(),mask)<0) {
            close(watch_);
            watch_=-1;
        }
        if(watch_<0) next_scan_=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    }
    // Lost hotplug events can leave an old fd at a newly reused event path.
    for(const auto& item:devices_) {
        const auto& device=*item.second;
        if(!device.from_node) continue;
        struct stat opened{},current{};
        if(fstat(device.fd,&opened)<0 || stat(device.identity.path.c_str(),&current)<0) {
            if(errno==ENOENT || errno==ENODEV || errno==ENXIO) gone_.push_back(item.first);
        } else if(opened.st_dev!=current.st_dev || opened.st_ino!=current.st_ino || opened.st_rdev!=current.st_rdev)
            gone_.push_back(item.first);
    }
    for(const int id:gone_) remove(id);
    gone_.clear();
    DIR* directory=opendir(directory_.c_str());
    if(!directory) { retry_scan_on_error(errno); return; }
    std::vector<std::string> names;
    for(;;) {
        errno=0;
        const auto* entry=readdir(directory);
        if(!entry) break;
        names.emplace_back(entry->d_name);
    }
    if(errno!=0) {
        retry_scan_=true;
        next_scan_=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    }
    closedir(directory);
    std::sort(names.begin(),names.end(),[](const std::string& a,const std::string& b) {
        return a.size()!=b.size()?a.size()<b.size():a<b;  // event2 before event10
    });
    for(const auto& name:names) open_node(name,accept_presses);
}
void Pads::open_node(const std::string& name,bool accept_presses) {
    if(name.rfind("event",0)!=0 || name.size()>32) return;
    const auto path=(directory_/name).string();
    for(const auto& item:devices_) {
        if(!item.second->from_node || item.second->identity.path!=path) continue;
        struct stat opened{},current{};
        if(fstat(item.second->fd,&opened)==0 && stat(path.c_str(),&current)==0 &&
           opened.st_dev==current.st_dev && opened.st_ino==current.st_ino && opened.st_rdev==current.st_rdev)
            return;
        remove(item.first);
        break;
    }
    if(directory_=="/dev/input" && sysfs_gamepad(name)==0) return;
    const int fd=open(path.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fd<0) { retry_scan_on_error(errno); return; }
    unsigned long keys[(KEY_MAX+long_bits)/long_bits]{},abs[(ABS_MAX+long_bits)/long_bits]{};
    if(ioctl_retry(fd,EVIOCGBIT(EV_KEY,sizeof keys),keys)<0 || !has(keys,BTN_SOUTH)) { close(fd); return; }
    decltype(keys) key_bits{};
    if(accept_presses && ioctl_retry(fd,EVIOCGKEY(sizeof key_bits),key_bits)<0) {
        retry_scan_on_error(errno);
        close(fd);
        return;
    }
    auto device=std::make_unique<Device>();
    device->fd=fd; device->from_node=true; device->identity.path=path;
    input_id id{}; if(ioctl_retry(fd,EVIOCGID,&id)==0) { device->identity.vendor=id.vendor; device->identity.product=id.product; }
    char label[256]{}; if(ioctl_retry(fd,EVIOCGNAME(sizeof label-1),label)>=0) device->identity.name=trim(label);
    int hats[2]{};
    if(ioctl_retry(fd,EVIOCGBIT(EV_ABS,sizeof abs),abs)>=0) {
        device->hat={has(abs,ABS_HAT0X),has(abs,ABS_HAT0Y)};
        for(int axis=0;axis<2;++axis) {
            input_absinfo info{};
            if(has(abs,axis==0?ABS_X:ABS_Y) && ioctl_retry(fd,EVIOCGABS(axis==0?ABS_X:ABS_Y),&info)==0) {
                device->min[axis]=info.minimum; device->max[axis]=info.maximum;
                if(accept_presses) device->axes[axis]=device->scale(axis,info.value);
            }
            if(device->hat[axis] && ioctl_retry(fd,EVIOCGABS(axis==0?ABS_HAT0X:ABS_HAT0Y),&info)==0) {
                device->hat_center[axis]=static_cast<int>((static_cast<std::int64_t>(info.minimum)+info.maximum)/2);
                hats[axis]=info.value;
            }
        }
    }
    device->map(keys);
    if(accept_presses) {
        for(std::size_t i=0;i<buttons;++i)
            device->down[i]=device->codes[i]>=0 && has(key_bits,device->codes[i]);
        device->seed_dpad(hats);
    } else device->unfocused_backlog=true;
    device->id=next_id_++;
    queue_.push({EventType::PadAdded,device->id});
    devices_.emplace(device->id,std::move(device));
}
bool Pads::update(bool focused,bool resync) {
    resynced_=false;
    const bool accept_presses=focused || background_;
    const int first_new_id=next_id_;
    if(watch_>=0) {
        alignas(inotify_event) char buffer[4096];
        bool rescan=false;
        ssize_t size;
        while(watch_>=0 && (size=::read(watch_,buffer,sizeof buffer))>0) {
            for(ssize_t offset=0;offset<size;) {
                const auto* event=reinterpret_cast<const inotify_event*>(buffer+offset);
                offset+=sizeof(inotify_event)+event->len;
                if(event->mask&(IN_IGNORED|IN_DELETE_SELF|IN_MOVE_SELF)) {
                    close(watch_);
                    watch_=-1;
                    rescan=true;
                    break;
                }
                if(event->mask&IN_Q_OVERFLOW) { rescan=true; continue; }
                if((event->mask&IN_ATTRIB) && !event->len) { rescan=true; continue; }
                if(!event->len) continue;
                if(event->mask&(IN_DELETE|IN_MOVED_FROM)) {
                    const auto path=(directory_/event->name).string();
                    for(const auto& item:devices_) {
                        if(!item.second->from_node || item.second->identity.path!=path) continue;
                        struct stat opened{},current{};
                        if(fstat(item.second->fd,&opened)<0 || stat(path.c_str(),&current)<0) {
                            if(errno==ENOENT || errno==ENODEV || errno==ENXIO) gone_.push_back(item.first);
                        } else if(opened.st_dev!=current.st_dev || opened.st_ino!=current.st_ino ||
                                  opened.st_rdev!=current.st_rdev) gone_.push_back(item.first);
                        break;
                    }
                    for(const int id:gone_) remove(id);
                    gone_.clear();
                } else open_node(event->name,accept_presses);
            }
        }
        if(rescan) scan(accept_presses);
    }
    if((watch_<0 || retry_scan_) && std::chrono::steady_clock::now()>=next_scan_) {
        scan(accept_presses);
    }
    for(auto& item:devices_) {
        auto& device=*item.second;
        if(device.from_node && device.id<first_new_id && (resync || device.needs_resync)) {
            if(!resync && std::chrono::steady_clock::now()<device.next_resync) continue;
            const bool retrying=device.needs_resync;
            if(!device.reopen(accept_presses)) gone_.push_back(device.id);
            else if(!retrying && device.needs_resync) resynced_=true;
        } else read(device,focused);
    }
    for(const int id:gone_) remove(id);
    gone_.clear();
    return resynced_;
}
void Pads::read(Device& device,bool focused) {
    bool accept_presses=focused || background_;
    if(accept_presses && device.unfocused_backlog) {
        if(device.from_node) {
            resynced_=true;
            if(!device.reopen(true)) gone_.push_back(device.id);
            return;
        }
        accept_presses=false;  // Streams have no snapshot. Suppress presses until drained.
    }
    constexpr int max_events_per_read=256;
    for(int count=0;count<max_events_per_read;++count) {
        // Never read ahead across a recovery snapshot.
        const auto size=::read(device.fd,device.partial.data()+device.partial_len,
                               sizeof(input_event)-device.partial_len);
        if(size<0 && errno==EINTR) continue;
        if(size<0 && errno==EAGAIN) {
            // Draining a physical pad cannot reveal controls held before it opened.
            if(!device.from_node) device.unfocused_backlog=false;
            return;
        }
        if(size<=0) { gone_.push_back(device.id); return; }  // unplugged (ENODEV) or writer closed
        device.partial_len+=static_cast<std::size_t>(size);
        if(device.partial_len<sizeof(input_event)) continue;
        input_event event;
        std::memcpy(&event,device.partial.data(),sizeof event);
        device.partial_len=0;
        if(!consume_event(device,event,accept_presses)) return;
    }
    device.unfocused_backlog=!accept_presses;
}
bool Pads::consume_event(Device& device,const input_event& event,bool accept_presses) {
    const auto key=event.type==EV_KEY && (event.value==0 || (event.value==1 && accept_presses))
        ? std::find(device.codes.begin(),device.codes.end(),event.code) : device.codes.end();
    if((key!=device.codes.end() && device.pending_keys.size()>=64) ||
       (event.type==EV_SYN && event.code==SYN_DROPPED)) {
        // Preserve hotplug notifications and input from unaffected pads in queue order.
        EventQueue kept;
        AppEvent queued;
        while(queue_.poll(queued)) {
            if(queued.which==device.id && (queued.type==EventType::PadButtonDown ||
               queued.type==EventType::PadButtonUp || queued.type==EventType::PadAxis)) continue;
            kept.push(std::move(queued));
        }
        queue_=std::move(kept);
        resynced_=true;
        if(device.from_node) {
            if(!device.reopen(accept_presses)) gone_.push_back(device.id);
            return false;
        }
        device.reset_state();
        device.dropped=true;
    } else if(device.dropped) {
        if(event.type==EV_SYN && event.code==SYN_REPORT) device.dropped=false;
    } else if(key!=device.codes.end()) {
        device.pending_keys.push_back({static_cast<PadButton>(key-device.codes.begin()),event.value!=0});
    } else if(event.type==EV_ABS) {
        const Device::PendingAxis sample{event.value,accept_presses};
        if(event.code==ABS_X || event.code==ABS_Y)
            device.pending_axes[event.code==ABS_X?0:1]=sample;
        else if(event.code==ABS_HAT0X || event.code==ABS_HAT0Y) {
            const int axis=event.code==ABS_HAT0X?0:1;
            if(device.hat[axis]) device.pending_hat[axis]=sample;
        }
    } else if(event.type==EV_SYN && event.code==SYN_REPORT) {
        for(int axis=0;axis<2;++axis) {
            if(const auto& sample=device.pending_axes[axis])
                set_axis(device,static_cast<PadAxis>(axis),device.scale(axis,sample->value),
                         sample->accept_presses && accept_presses);
        }
        device.publish_axes(queue_);
        const auto apply_hat=[&](bool pressed) {
            for(int axis=0;axis<2;++axis) {
                const auto& sample=device.pending_hat[axis];
                if(!sample) continue;
                const int value=sample->value,center=device.hat_center[axis];
                const bool allowed=sample->accept_presses && accept_presses;
                if((value<center)==pressed)
                    device.hat_state(axis==0?PadButton::DpadLeft:PadButton::DpadUp,pressed,allowed);
                if((value>center)==pressed)
                    device.hat_state(axis==0?PadButton::DpadRight:PadButton::DpadDown,pressed,allowed);
            }
        };
        const auto publish=[&](PadButton button) {
            const auto i=at(button);
            if(!accept_presses && !device.down[i]) device.key_dpad[i]=device.hat_dpad[i]=false;
            set_button(device,button,device.key_dpad[i] || device.hat_dpad[i],accept_presses);
        };
        // Keep both incoming and outgoing hat directions held through key handoffs.
        apply_hat(true);
        for(const auto& edge:device.pending_keys) {
            const auto button=edge.button;
            if(button>=PadButton::DpadUp && button<=PadButton::DpadRight) {
                device.key_state(button,edge.pressed,accept_presses);
                publish(button);
            } else set_button(device,button,edge.pressed,accept_presses);
        }
        apply_hat(false);
        for(auto button:{PadButton::DpadUp,PadButton::DpadDown,PadButton::DpadLeft,PadButton::DpadRight})
            publish(button);
        device.pending_keys.clear();
        device.pending_axes={};
        device.pending_hat={};
    }
    return true;
}
bool Pads::Device::reopen(bool accept_presses) {
    const int fresh=open(identity.path.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    if(fresh<0 && (errno==EACCES || errno==EPERM)) {
        // The existing descriptor may still be readable after a permission change.
        input_event stale[64];
        for(int batch=0;batch<16;++batch) {
            const auto size=::read(fd,stale,sizeof stale);
            if(size==0) return false;
            if(size<0 && errno==EAGAIN) return snapshot_fresh_fd(fd,accept_presses);
            if(size<0 && errno!=EINTR) return retry_snapshot(errno);
        }
        return retry_snapshot(EAGAIN);
    }
    if(fresh<0) return retry_snapshot(errno);
    struct stat old_node{},new_node{};
    if(fstat(fd,&old_node)<0 || fstat(fresh,&new_node)<0) {
        const int error=errno;
        close(fresh);
        return retry_snapshot(error);
    }
    if(old_node.st_dev!=new_node.st_dev || old_node.st_ino!=new_node.st_ino ||
       old_node.st_rdev!=new_node.st_rdev) {
        close(fresh);
        return false;
    }
    const bool connected=snapshot_fresh_fd(fresh,accept_presses);
    if(connected && !needs_resync) {
        close(fd);
        fd=fresh;
    } else close(fresh);
    return connected;
}

bool Pads::Device::snapshot_fresh_fd(int fresh,bool accept_presses) {
    reset_state();
    needs_resync=false;
    unsigned long keys[(KEY_MAX+long_bits)/long_bits]{};
    if(ioctl_retry(fresh,EVIOCGKEY(sizeof keys),keys)<0) return retry_snapshot(errno);
    for(std::size_t i=0;i<buttons;++i)
        down[i]=accept_presses && codes[i]>=0 && has(keys,codes[i]);

    int hats[2]{hat_center[0],hat_center[1]};
    for(int axis=0;axis<2;++axis) {
        input_absinfo info{};
        if(ioctl_retry(fresh,EVIOCGABS(axis==0?ABS_X:ABS_Y),&info)==0) {
            if(accept_presses) axes[axis]=scale(axis,info.value);
        } else if(errno!=EINVAL) return retry_snapshot(errno);  // A pad may lack a stick axis.
        if(hat[axis]) {
            if(ioctl_retry(fresh,EVIOCGABS(axis==0?ABS_HAT0X:ABS_HAT0Y),&info)<0) return retry_snapshot(errno);
            if(accept_presses) hats[axis]=info.value;
        }
    }

    // Fold changes into the recovery snapshot silently.
    for(unsigned count=0;;) {
        input_event event{};
        const auto size=::read(fresh,&event,sizeof event);
        if(size<0 && errno==EINTR) continue;
        if(size<0 && errno==EAGAIN) break;
        if(size<0) return retry_snapshot(errno);
        if(size==0) return false;
        if(size!=sizeof event || ++count>=256 || (event.type==EV_SYN && event.code==SYN_DROPPED))
            return retry_snapshot(EAGAIN);
        if(!accept_presses) continue;
        if(event.type==EV_KEY && (event.value==0 || event.value==1)) {
            for(std::size_t i=0;i<buttons;++i)
                if(codes[i]==event.code) down[i]=event.value!=0;
        } else if(event.type==EV_ABS) {
            if(event.code==ABS_X || event.code==ABS_Y) {
                const int axis=event.code==ABS_X?0:1;
                axes[axis]=scale(axis,event.value);
            } else if(event.code==ABS_HAT0X || event.code==ABS_HAT0Y) {
                const int axis=event.code==ABS_HAT0X?0:1;
                if(hat[axis]) hats[axis]=event.value;
            }
        }
    }
    seed_dpad(hats);
    unfocused_backlog=!accept_presses;
    return true;
}
void Pads::Device::seed_dpad(const int (&hats)[2]) {
    hat_dpad[at(PadButton::DpadLeft)]=hats[0]<hat_center[0];
    hat_dpad[at(PadButton::DpadRight)]=hats[0]>hat_center[0];
    hat_dpad[at(PadButton::DpadUp)]=hats[1]<hat_center[1];
    hat_dpad[at(PadButton::DpadDown)]=hats[1]>hat_center[1];
    for(auto button:{PadButton::DpadUp,PadButton::DpadDown,PadButton::DpadLeft,PadButton::DpadRight}) {
        const auto i=at(button);
        key_dpad[i]=down[i];
        down[i]=key_dpad[i] || hat_dpad[i];
    }
}
void Pads::set_button(Device& device,PadButton button,bool down,bool accept_presses) {
    if(down && !accept_presses) return;
    auto&& state=device.down[at(button)];
    if(state==down) return;
    state=down;
    AppEvent event{down?EventType::PadButtonDown:EventType::PadButtonUp,device.id,static_cast<int>(button)};
    event.nintendo=device.identity.vendor==nintendo;
    queue_.push(std::move(event));
}
void Pads::set_axis(Device& device,PadAxis axis,int value,bool accept_presses) {
    int& state=device.axes[static_cast<int>(axis)];
    if(!accept_presses) value=std::clamp(value,std::min(state,0),std::max(state,0));
    if(state==value) return;
    state=value;
    device.changed_axis=static_cast<int>(axis);
}
void Pads::remove(int id) {
    const auto found=devices_.find(id);
    if(found==devices_.end()) return;
    close(found->second->fd);
    if(found->second->writer>=0) close(found->second->writer);
    devices_.erase(found);
    queue_.push({EventType::PadRemoved,id});
}
void Pads::poll_fds(std::vector<pollfd>& fds) const {
    for(const auto& item:devices_)
        if(!item.second->needs_resync) fds.push_back({item.second->fd,POLLIN,0});
}
std::vector<int> Pads::ids() const {
    std::vector<int> result;
    for(const auto& item:devices_) result.push_back(item.first);
    return result;
}
const PadIdentity* Pads::identity(int id) const {
    const auto found=devices_.find(id);
    return found==devices_.end()?nullptr:&found->second->identity;
}
bool Pads::button(int id,PadButton button) const {
    if(at(button)>=buttons) return false;
    const auto found=devices_.find(id);
    return found!=devices_.end() && found->second->down[at(button)];
}
int Pads::axis(int id,PadAxis axis) const {
    if(axis!=PadAxis::LeftX && axis!=PadAxis::LeftY) return 0;
    const auto found=devices_.find(id);
    return found==devices_.end()?0:found->second->axes[static_cast<int>(axis)];
}
int Pads::attach_virtual(const PadIdentity& identity,int fd) {
    auto device=std::make_unique<Device>();
    if(fd<0) {
        int ends[2];
        if(pipe2(ends,O_CLOEXEC|O_NONBLOCK)<0) return 0;
        fd=ends[0]; device->writer=ends[1];
    } else {
        const int flags=fcntl(fd,F_GETFL);
        if(flags<0 || fcntl(fd,F_SETFD,FD_CLOEXEC)<0 || fcntl(fd,F_SETFL,flags|O_NONBLOCK)<0) {
            close(fd);
            return 0;
        }
    }
    device->fd=fd; device->identity=identity; device->hat={true,true}; device->map(nullptr);
    device->id=next_id_++;
    queue_.push({EventType::PadAdded,device->id});
    const int id=device->id;
    devices_.emplace(id,std::move(device));
    return id;
}
bool Pads::detach_virtual(int id) {
    const auto found=devices_.find(id);
    if(found==devices_.end() || found->second->from_node) return false;
    remove(id); return true;
}
bool Pads::write_event(Device& device,int type,int code,int value) {
    if(device.writer<0) return false;
    input_event events[2]{};
    events[0].type=static_cast<__u16>(type); events[0].code=static_cast<__u16>(code); events[0].value=value;
    events[1].type=EV_SYN; events[1].code=SYN_REPORT;
    return ::write(device.writer,events,sizeof events)==static_cast<ssize_t>(sizeof events);
}
bool Pads::set_virtual_button(int id,PadButton button,bool down) {
    if(at(button)>=buttons) return false;
    const auto found=devices_.find(id);
    return found!=devices_.end() && found->second->codes[at(button)]>=0 &&
        write_event(*found->second,EV_KEY,found->second->codes[at(button)],down?1:0);
}
bool Pads::set_virtual_axis(int id,PadAxis axis,int value) {
    if(axis!=PadAxis::LeftX && axis!=PadAxis::LeftY) return false;
    const auto found=devices_.find(id);
    return found!=devices_.end() && write_event(*found->second,EV_ABS,axis==PadAxis::LeftX?ABS_X:ABS_Y,value);
}
} // namespace claw
