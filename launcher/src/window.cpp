#include "window.hpp"
#include "text-input-unstable-v3-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <type_traits>
#include <unordered_map>
#include <unistd.h>

namespace claw {
namespace {
double monotonic() { timespec t{}; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec+t.tv_nsec/1e9; }
} // namespace

struct Window::Impl {
    EventQueue& queue;
    const bool offscreen;
    int width,height;  // window size; before the first configure the requested one
    // Allocate SHM lazily and keep listener addresses stable.
    struct Buffer { Impl* owner=nullptr; wl_buffer* buffer=nullptr; void* data=nullptr; std::size_t size=0; int width=0,height=0; bool busy=false; };
    std::array<Buffer,4> buffers;
    bool skip_frame=false,redraw_on_release=false;
    int current=-1;                    // the buffer the renderer draws into
    std::vector<std::uint32_t> memory; // hidden window
    wl_shm* shm=nullptr;
    wl_display* display=nullptr;
    wl_registry* registry=nullptr;
    wl_compositor* compositor=nullptr;
    std::uint32_t compositor_version=0;
    xdg_wm_base* wm_base=nullptr;
    wl_seat* seat=nullptr;
    struct Seat { std::uint32_t name; wl_seat* proxy; std::uint32_t caps=0; };
    std::vector<Seat> seats;
    std::uint32_t seat_version=0;
    wl_keyboard* keyboard=nullptr;
    wl_pointer* pointer=nullptr;
    wl_touch* touch=nullptr;
    xdg_activation_v1* activation=nullptr;
    xdg_activation_token_v1* token=nullptr;
    zxdg_decoration_manager_v1* decorations=nullptr;
    zxdg_toplevel_decoration_v1* decoration=nullptr;
    zwp_text_input_manager_v3* text_manager=nullptr;
    zwp_text_input_v3* text_input=nullptr;
    wl_surface* wsurface=nullptr;
    xdg_surface* xsurface=nullptr;
    xdg_toplevel* toplevel=nullptr;
    bool configured=false,closed=false,activated=false,pending_activated=false,prepared=false;
    int pending_width=0,pending_height=0;
    int configured_width=0,configured_height=0;
    struct Output { Impl* owner=nullptr; wl_output* output=nullptr; std::uint32_t name=0,version=0; std::int32_t mode_w=0,mode_h=0,scale=1,transform=0; int w=0,h=0; bool on=false; };
    std::vector<std::unique_ptr<Output>> outputs;
    std::optional<std::uint32_t> grab_serial;  // last user action on the active seat
    std::size_t display_slot=0,repeat_slot=0;
    xkb_context* xkb=nullptr;
    xkb_keymap* keymap=nullptr;
    xkb_state* state=nullptr;
    xkb_compose_table* compose_table=nullptr;
    xkb_compose_state* compose=nullptr;
    bool compose_loaded=false,keyboard_focus=false;
    int repeat_rate=25,repeat_delay=600,repeat_fd=-1;
    bool repeat_known=false;
    std::unordered_map<std::uint32_t,std::uint32_t> pressed_syms;
    struct { bool down=false,composed=false,text_suppressed=false; std::uint32_t key=0,sym=0,time=0; double pressed=0,next=0; std::string text; } repeat;
    bool text_active=false,text_focused=false,text_enabled=false,text_sensitive=false;
    Area area,sent_area;
    std::string committed;
    Preedit pending_preedit,active_preedit;
    std::uint32_t text_commit_serial=0,text_enable_serial=0;
    struct Point { std::int32_t id; double x,y; };
    std::vector<Point> points;

    Impl(EventQueue& events,bool hidden,int w,int h):queue(events),offscreen(hidden),width(w),height(h) {}
    ~Impl();
    void push(EventType type) { queue.push({type}); }

    // ---- frames ----------------------------------------------------------------
    static void buffer_release(void* data,wl_buffer*) {
        auto& b=*static_cast<Buffer*>(data);
        b.busy=false;
        b.owner->skip_frame=false;
        if(b.owner->redraw_on_release) {
            b.owner->redraw_on_release=false;
            b.owner->push(EventType::Exposed);
        }
    }
    static constexpr wl_buffer_listener buffer_listener{buffer_release};
    void destroy(Buffer& b) {
        if(b.buffer) wl_buffer_destroy(b.buffer);
        if(b.data) munmap(b.data,b.size);
        b=Buffer{};
    }
    bool create(Buffer& b) {
        if(width<=0 || height<=0) return false;
        const auto row_bytes=static_cast<std::uint64_t>(width)*4;
        if(row_bytes>INT32_MAX || row_bytes*static_cast<std::uint64_t>(height)>INT32_MAX) return false;
        const auto stride=static_cast<std::int32_t>(row_bytes);
        const auto size=static_cast<std::size_t>(stride)*height;
        const int fd=memfd_create("claw-launcher",MFD_CLOEXEC);
        if(fd<0) return false;
        int error;
        do { error=posix_fallocate(fd,0,static_cast<off_t>(size)); } while(error==EINTR);
        if(error!=0) { close(fd); return false; }
        void* data=mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if(data==MAP_FAILED) { close(fd); return false; }
        wl_shm_pool* pool=wl_shm_create_pool(shm,fd,static_cast<std::int32_t>(size));
        if(!pool) { munmap(data,size); close(fd); return false; }
        b.buffer=wl_shm_pool_create_buffer(pool,0,width,height,stride,WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool); close(fd);
        if(!b.buffer) { munmap(data,size); return false; }
        b.owner=this; b.data=data; b.size=size; b.width=width; b.height=height; b.busy=false;
        wl_buffer_add_listener(b.buffer,&buffer_listener,&b);
        return true;
    }
    static bool valid_offscreen(int w,int h) {
        if(w<=0 || h<=0) return false;
        const auto stride=static_cast<std::uint64_t>(w)*4;
        return stride<=INT32_MAX && stride*static_cast<std::uint64_t>(h)<=INT32_MAX;
    }
    static void validate_offscreen(int w,int h) {
        if(!valid_offscreen(w,h))
            throw std::runtime_error("Invalid offscreen canvas dimensions");
    }
    Canvas canvas() {
        skip_frame=false;
        if(offscreen) {
            validate_offscreen(width,height);
            memory.resize(static_cast<std::size_t>(width)*height);
            return {memory.data(),width,height,width};
        }
        for(std::size_t i=0;i<buffers.size();++i) {
            auto& b=buffers[i];
            if(b.busy) continue;
            if(b.buffer && (b.width!=width || b.height!=height)) destroy(b);
            if(!b.buffer && !create(b)) {
                std::fprintf(stderr,"Failed to allocate %dx%d Wayland SHM frame\n",width,height);
                current=-1; skip_frame=true;
                push(EventType::Quit);
                return {};
            }
            current=static_cast<int>(i);
            return {static_cast<std::uint32_t*>(b.data),b.width,b.height,b.width};
        }
        current=-1;
        skip_frame=true;
        if(redraw_on_release) return {};
        redraw_on_release=true;
        if(wl_display_dispatch_pending(display)<0) push(EventType::Quit);
        wl_display_flush(display);
        return {};
    }

    // ---- Wayland setup --------------------------------------------------------
    void connect() {
        display=wl_display_connect(nullptr);
        if(!display) throw std::runtime_error("Wayland display unavailable");
        repeat_fd=timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC|TFD_NONBLOCK);
        auto* globals=wl_display_get_registry(display);
        if(!globals) throw std::runtime_error("Cannot create Wayland registry");
        registry=globals;
        wl_registry_add_listener(registry,&registry_listener,this);
        wl_display_roundtrip(display);
        if(!compositor || !wm_base || !shm) throw std::runtime_error("Compositor lacks xdg-shell or wl_shm");
        wl_display_roundtrip(display);  // seat capabilities, keymap, repeat rate, screen modes
        map();
    }
    // Output modes are a fallback only for dimensions left to the client.
    void fit() {
        int w=configured_width,h=configured_height;
        if(w<=0 || h<=0) {
            for(const auto& o:outputs) if(o->on && o->w>0 && o->h>0) {
                if(configured_width<=0) w=w>0?std::min(w,o->w):o->w;
                if(configured_height<=0) h=h>0?std::min(h,o->h):o->h;
            }
            if(w<=0) w=width>0?width:1280;
            if(h<=0) h=height>0?height:720;
        }
        constexpr int max_pixels=INT32_MAX/4;
        if(w>max_pixels/h) {
            const double scale=std::sqrt(static_cast<double>(max_pixels)/w/h);
            w=std::clamp(static_cast<int>(w*scale),1,max_pixels);
            h=std::clamp(static_cast<int>(h*scale),1,max_pixels/w);
        }
        if(w==width && h==height) return;
        width=w; height=h;
        opaque_region(); push(EventType::Resized);
    }
    void opaque_region() {
        if(!wsurface) return;
        wl_region* region=wl_compositor_create_region(compositor);
        if(!region) return;
        wl_region_add(region,0,0,width,height);
        wl_surface_set_opaque_region(wsurface,region);
        wl_region_destroy(region);
    }
    void map() {
        if(toplevel) return;
        closed=false;
        pending_width=pending_height=0;
        wsurface=wl_compositor_create_surface(compositor);
        if(!wsurface) throw std::runtime_error("Cannot create Wayland surface");
        wl_surface_add_listener(wsurface,&wsurface_listener,this);
        xsurface=xdg_wm_base_get_xdg_surface(wm_base,wsurface);
        if(!xsurface) { unmap(); throw std::runtime_error("Cannot create xdg surface"); }
        xdg_surface_add_listener(xsurface,&surface_listener,this);
        toplevel=xdg_surface_get_toplevel(xsurface);
        if(!toplevel) { unmap(); throw std::runtime_error("Cannot create xdg toplevel"); }
        xdg_toplevel_add_listener(toplevel,&toplevel_listener,this);
        xdg_toplevel_set_app_id(toplevel,"claw-launcher");
        xdg_toplevel_set_title(toplevel,"Claw");
        if(decorations) {
            // Client-side mode with nothing drawn: no decorations even if never made fullscreen.
            decoration=zxdg_decoration_manager_v1_get_toplevel_decoration(decorations,toplevel);
            if(decoration) {
                zxdg_toplevel_decoration_v1_add_listener(decoration,&decoration_listener,this);
                zxdg_toplevel_decoration_v1_set_mode(decoration,ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
            }
        }
        xdg_toplevel_set_fullscreen(toplevel,nullptr);
        opaque_region();
        configured=false;
        wl_surface_commit(wsurface);
        while(!configured && !closed) if(wl_display_dispatch(display)<0) throw std::runtime_error("Wayland connection lost");
    }
    void unmap() {
        if(token) { xdg_activation_token_v1_destroy(token); token=nullptr; }
        if(!wsurface) return;
        if(decoration) { zxdg_toplevel_decoration_v1_destroy(decoration); decoration=nullptr; }
        if(toplevel) { xdg_toplevel_destroy(toplevel); toplevel=nullptr; }
        if(xsurface) { xdg_surface_destroy(xsurface); xsurface=nullptr; }
        for(auto& output:outputs) output->on=false;
        touch_cancel(this,touch);
        keyboard_focus=false;
        release_pressed_keys();
        clear_text_focus();
        if(compose) xkb_compose_state_reset(compose);
        configured=false; pending_activated=false;
        if(activated) { activated=false; push(EventType::FocusLost); }
        wl_surface_destroy(wsurface); wsurface=nullptr;
    }

    // ---- registry, shell -------------------------------------------------------
    static void release_seat(wl_seat* proxy) {
        if(wl_seat_get_version(proxy)>=WL_SEAT_RELEASE_SINCE_VERSION) wl_seat_release(proxy);
        else wl_seat_destroy(proxy);
    }
    void bind_seat() {
        const auto score=[](std::uint32_t caps) {
            return (caps&WL_SEAT_CAPABILITY_KEYBOARD?4:0)+(caps&WL_SEAT_CAPABILITY_TOUCH?2:0)+(caps&WL_SEAT_CAPABILITY_POINTER?1:0);
        };
        auto next=std::find_if(seats.begin(),seats.end(),[&](const Seat& s) { return s.proxy==seat && s.caps; });
        for(auto it=seats.begin();it!=seats.end();++it)
            if(score(it->caps)>(next==seats.end()?0:score(next->caps))) next=it;
        if(seat && (next==seats.end() || next->proxy!=seat)) {
            clear_text_focus();
            apply_capabilities(this,seat,0);
            if(text_input) zwp_text_input_v3_destroy(text_input);
            text_input=nullptr; seat=nullptr; seat_version=0;
            if(token) { xdg_activation_token_v1_destroy(token); token=nullptr; }
            grab_serial.reset(); repeat_known=false; repeat_rate=25; repeat_delay=600;
        }
        if(next==seats.end()) return;
        seat=next->proxy;
        seat_version=wl_seat_get_version(seat);
        apply_capabilities(this,seat,next->caps);
        if(text_manager && seat && !text_input) {
            auto* input=zwp_text_input_manager_v3_get_text_input(text_manager,seat);
            if(!input) return;
            text_commit_serial=text_enable_serial=0;
            text_input=input;
            zwp_text_input_v3_add_listener(text_input,&text_input_listener,this);
        }
    }
    static void global(void* data,wl_registry* registry,std::uint32_t name,const char* interface,std::uint32_t version) {
        auto& w=*static_cast<Impl*>(data);
        auto bind=[&](auto*& target,const wl_interface* type,std::uint32_t highest) {
            auto* proxy=wl_registry_bind(registry,name,type,std::min(version,highest));
            if(!proxy) return false;
            target=static_cast<std::remove_reference_t<decltype(target)>>(proxy);
            return true;
        };
        if(std::strcmp(interface,wl_compositor_interface.name)==0) {
            if(!bind(w.compositor,&wl_compositor_interface,4)) return;
            w.compositor_version=wl_compositor_get_version(w.compositor);
        }
        else if(std::strcmp(interface,wl_shm_interface.name)==0) bind(w.shm,&wl_shm_interface,1);
        else if(std::strcmp(interface,xdg_wm_base_interface.name)==0) {
            if(!bind(w.wm_base,&xdg_wm_base_interface,5)) return;
            xdg_wm_base_add_listener(w.wm_base,&wm_base_listener,&w);
        } else if(std::strcmp(interface,wl_seat_interface.name)==0) {
            wl_seat* proxy=nullptr;
            if(!bind(proxy,&wl_seat_interface,7)) return;
            w.seats.push_back({name,proxy});
            wl_seat_add_listener(proxy,&seat_listener,&w);
        } else if(std::strcmp(interface,xdg_activation_v1_interface.name)==0)
            bind(w.activation,&xdg_activation_v1_interface,1);
        else if(std::strcmp(interface,zxdg_decoration_manager_v1_interface.name)==0)
            bind(w.decorations,&zxdg_decoration_manager_v1_interface,1);
        else if(std::strcmp(interface,zwp_text_input_manager_v3_interface.name)==0) {
            if(!bind(w.text_manager,&zwp_text_input_manager_v3_interface,1)) return;
            w.bind_seat();
        } else if(std::strcmp(interface,wl_output_interface.name)==0) {
            auto o=std::make_unique<Output>(); o->owner=&w; o->name=name;
            if(!bind(o->output,&wl_output_interface,3)) return;
            o->version=wl_output_get_version(o->output);
            wl_output_add_listener(o->output,&output_listener,o.get());
            w.outputs.push_back(std::move(o));
        }
    }
    static void global_remove(void* data,wl_registry*,std::uint32_t name) {
        auto& w=*static_cast<Impl*>(data);
        const auto removed=std::find_if(w.seats.begin(),w.seats.end(),[&](const Seat& s) { return s.name==name; });
        if(removed!=w.seats.end()) {
            auto* proxy=removed->proxy;
            w.seats.erase(removed);
            if(w.seat==proxy) w.bind_seat();
            release_seat(proxy);
            return;
        }
        const auto gone=std::find_if(w.outputs.begin(),w.outputs.end(),[&](const auto& o) { return o->name==name; });
        if(gone==w.outputs.end()) return;
        release(**gone); w.outputs.erase(gone); w.fit();
    }
    static constexpr wl_registry_listener registry_listener{global,global_remove};
    static void release(Output& o) {
        if(wl_output_get_version(o.output)>=WL_OUTPUT_RELEASE_SINCE_VERSION) wl_output_release(o.output); else wl_output_destroy(o.output);
    }

    // ---- screens ---------------------------------------------------------------
    static void output_geometry(void* data,wl_output*,std::int32_t,std::int32_t,std::int32_t,std::int32_t,std::int32_t,const char*,const char*,std::int32_t transform) {
        static_cast<Output*>(data)->transform=transform;
        if(auto* o=static_cast<Output*>(data); o->version<2) output_done(data,o->output);
    }
    static void output_mode(void* data,wl_output*,std::uint32_t flags,std::int32_t width,std::int32_t height,std::int32_t) {
        auto& o=*static_cast<Output*>(data);
        if(!(flags&WL_OUTPUT_MODE_CURRENT)) return;
        o.mode_w=width; o.mode_h=height;
        if(o.version<2) output_done(data,o.output);
    }
    static void output_done(void* data,wl_output*) {
        auto& o=*static_cast<Output*>(data);
        const bool turned=o.transform&1;  // 90 or 270 degrees, flipped or not
        const int scale=std::max(1,o.scale);
        o.w=(turned?o.mode_h:o.mode_w)/scale; o.h=(turned?o.mode_w:o.mode_h)/scale;
        if(o.on || o.version<2) o.owner->fit();
    }
    static void output_scale(void* data,wl_output*,std::int32_t factor) { static_cast<Output*>(data)->scale=factor; }
    static void output_name(void*,wl_output*,const char*) {}
    static void output_description(void*,wl_output*,const char*) {}
    static constexpr wl_output_listener output_listener{output_geometry,output_mode,output_done,output_scale,output_name,output_description};
    void on_output(wl_output* output,bool on) {
        for(auto& o:outputs) if(o->output==output) o->on=on;
        fit();
    }
    static void surface_enter(void* data,wl_surface*,wl_output* output) { static_cast<Impl*>(data)->on_output(output,true); }
    static void surface_leave(void* data,wl_surface*,wl_output* output) { static_cast<Impl*>(data)->on_output(output,false); }
    static void surface_buffer_scale(void*,wl_surface*,std::int32_t) {}
    static void surface_buffer_transform(void*,wl_surface*,std::uint32_t) {}
    static constexpr wl_surface_listener wsurface_listener{surface_enter,surface_leave,surface_buffer_scale,surface_buffer_transform};
    static void ping(void*,xdg_wm_base* base,std::uint32_t serial) { xdg_wm_base_pong(base,serial); }
    static constexpr xdg_wm_base_listener wm_base_listener{ping};
    static void surface_configure(void* data,xdg_surface* surface,std::uint32_t serial) {
        auto& w=*static_cast<Impl*>(data);
        xdg_surface_ack_configure(surface,serial);
        w.configured_width=w.pending_width;
        w.configured_height=w.pending_height;
        w.configured=true;
        w.fit();
        if(w.pending_activated!=w.activated) {
            w.activated=w.pending_activated;
            w.push(w.activated?EventType::FocusGained:EventType::FocusLost);
        }
        w.push(EventType::Exposed);
    }
    static constexpr xdg_surface_listener surface_listener{surface_configure};
    static void toplevel_configure(void* data,xdg_toplevel*,std::int32_t width,std::int32_t height,wl_array* states) {
        auto& w=*static_cast<Impl*>(data);
        w.pending_width=width; w.pending_height=height; w.pending_activated=false;
        const auto* state=static_cast<const std::uint32_t*>(states->data);
        for(std::size_t i=0;i<states->size/sizeof(std::uint32_t);++i)
            if(state[i]==XDG_TOPLEVEL_STATE_ACTIVATED) w.pending_activated=true;
    }
    static void toplevel_close(void* data,xdg_toplevel*) {
        auto& w=*static_cast<Impl*>(data);
        w.closed=true; w.push(EventType::Quit);
    }
    static void toplevel_bounds(void*,xdg_toplevel*,std::int32_t,std::int32_t) {}
    static void toplevel_capabilities(void*,xdg_toplevel*,wl_array*) {}
    static constexpr xdg_toplevel_listener toplevel_listener{toplevel_configure,toplevel_close,toplevel_bounds,toplevel_capabilities};
    static void decoration_configure(void*,zxdg_toplevel_decoration_v1*,std::uint32_t) {}
    static constexpr zxdg_toplevel_decoration_v1_listener decoration_listener{decoration_configure};
    static void token_done(void* data,xdg_activation_token_v1* token,const char* name) {
        auto& w=*static_cast<Impl*>(data);
        if(token==w.token && w.toplevel) xdg_activation_v1_activate(w.activation,name,w.wsurface);
        if(token==w.token) w.token=nullptr;
        xdg_activation_token_v1_destroy(token);
    }
    static constexpr xdg_activation_token_v1_listener token_listener{token_done};

    // ---- seat ------------------------------------------------------------------
    void release_pressed_keys() {
        for(const auto& pressed:pressed_syms) {
            AppEvent event{EventType::KeyUp}; event.key=pressed.second;
            queue.push(std::move(event));
        }
        pressed_syms.clear();
    }
    static void capabilities(void* data,wl_seat* seat,std::uint32_t caps) {
        auto& w=*static_cast<Impl*>(data);
        for(auto& advertised:w.seats) if(advertised.proxy==seat) {
            advertised.caps=caps&(WL_SEAT_CAPABILITY_KEYBOARD|WL_SEAT_CAPABILITY_POINTER|WL_SEAT_CAPABILITY_TOUCH);
            w.bind_seat();
            return;
        }
    }
    static void apply_capabilities(void* data,wl_seat* seat,std::uint32_t caps) {
        auto& w=*static_cast<Impl*>(data);
        const bool release=w.seat_version>=3;
        if((caps&WL_SEAT_CAPABILITY_KEYBOARD) && !w.keyboard) {
            if(auto* keyboard=wl_seat_get_keyboard(seat)) {
                w.keyboard=keyboard; wl_keyboard_add_listener(keyboard,&keyboard_listener,&w);
            }
        } else if(!(caps&WL_SEAT_CAPABILITY_KEYBOARD) && w.keyboard) {
            if(release) wl_keyboard_release(w.keyboard); else wl_keyboard_destroy(w.keyboard);
            w.keyboard=nullptr; w.keyboard_focus=false; w.release_pressed_keys(); w.stop_repeat(); w.update_text_input();
        }
        if((caps&WL_SEAT_CAPABILITY_POINTER) && !w.pointer) {
            if(auto* pointer=wl_seat_get_pointer(seat)) {
                w.pointer=pointer; wl_pointer_add_listener(pointer,&pointer_listener,&w);
            }
        } else if(!(caps&WL_SEAT_CAPABILITY_POINTER) && w.pointer) {
            if(release) wl_pointer_release(w.pointer); else wl_pointer_destroy(w.pointer);
            w.pointer=nullptr;
        }
        if((caps&WL_SEAT_CAPABILITY_TOUCH) && !w.touch) {
            if(auto* touch=wl_seat_get_touch(seat)) {
                w.touch=touch; wl_touch_add_listener(touch,&touch_listener,&w);
            }
        } else if(!(caps&WL_SEAT_CAPABILITY_TOUCH) && w.touch) {
            touch_cancel(data,w.touch);
            if(release) wl_touch_release(w.touch); else wl_touch_destroy(w.touch);
            w.touch=nullptr;
        }
    }
    static void seat_name(void*,wl_seat*,const char*) {}
    static constexpr wl_seat_listener seat_listener{capabilities,seat_name};

    // ---- pointer: only hidden (SDL_HideCursor); its input is ignored like SDL's mouse events
    static void pointer_enter(void*,wl_pointer* pointer,std::uint32_t serial,wl_surface*,wl_fixed_t,wl_fixed_t) {
        wl_pointer_set_cursor(pointer,serial,nullptr,0,0);
    }
    static void pointer_leave(void*,wl_pointer*,std::uint32_t,wl_surface*) {}
    static void pointer_motion(void* data,wl_pointer*,std::uint32_t,wl_fixed_t,wl_fixed_t) { static_cast<Impl*>(data)->push(EventType::MouseMotion); }
    static void pointer_button(void* data,wl_pointer*,std::uint32_t serial,std::uint32_t,std::uint32_t button,std::uint32_t state) {
        auto& w=*static_cast<Impl*>(data);
        const bool down=state==WL_POINTER_BUTTON_STATE_PRESSED;
        if(down) w.grab_serial=serial;
        w.queue.push({down?EventType::MouseButtonDown:EventType::MouseButtonUp,0,static_cast<int>(button)});
    }
    static void pointer_axis(void* data,wl_pointer*,std::uint32_t,std::uint32_t,wl_fixed_t) { static_cast<Impl*>(data)->push(EventType::MouseWheel); }
    static void pointer_frame(void*,wl_pointer*) {}
    static void pointer_source(void*,wl_pointer*,std::uint32_t) {}
    static void pointer_stop(void*,wl_pointer*,std::uint32_t,std::uint32_t) {}
    static void pointer_discrete(void*,wl_pointer*,std::uint32_t,std::int32_t) {}
    static wl_pointer_listener make_pointer_listener() {
        wl_pointer_listener result{};
        result.enter=pointer_enter; result.leave=pointer_leave; result.motion=pointer_motion; result.button=pointer_button;
        result.axis=pointer_axis; result.frame=pointer_frame; result.axis_source=pointer_source; result.axis_stop=pointer_stop;
        result.axis_discrete=pointer_discrete;
        return result;
    }
    static const wl_pointer_listener pointer_listener;

    // ---- touch: SDL's normalisation, down by (size-1), motion and up by size -----------
    void finger(EventType type,std::int32_t id,double x,double y,bool down) {
        AppEvent event{type}; event.finger=static_cast<std::int64_t>(id)+1;
        if(down) {
            event.x=width<=1?.5f:static_cast<float>(x/(width-1));
            event.y=height<=1?.5f:static_cast<float>(y/(height-1));
        } else { event.x=static_cast<float>(x/width); event.y=static_cast<float>(y/height); }
        queue.push(std::move(event));
    }
    static void touch_down(void* data,wl_touch*,std::uint32_t serial,std::uint32_t,wl_surface* surface,std::int32_t id,wl_fixed_t x,wl_fixed_t y) {
        auto& w=*static_cast<Impl*>(data);
        if(!surface || surface!=w.wsurface) return;
        w.grab_serial=serial;
        w.points.push_back({id,wl_fixed_to_double(x),wl_fixed_to_double(y)});
        w.finger(EventType::FingerDown,id,wl_fixed_to_double(x),wl_fixed_to_double(y),true);
    }
    static void touch_up(void* data,wl_touch*,std::uint32_t,std::uint32_t,std::int32_t id) {
        auto& w=*static_cast<Impl*>(data);
        const auto found=std::find_if(w.points.begin(),w.points.end(),[id](const Point& p) { return p.id==id; });
        if(found==w.points.end()) return;
        const Point point=*found; w.points.erase(found);
        w.finger(EventType::FingerUp,id,point.x,point.y,false);
    }
    static void touch_motion(void* data,wl_touch*,std::uint32_t,std::int32_t id,wl_fixed_t x,wl_fixed_t y) {
        auto& w=*static_cast<Impl*>(data);
        for(auto& point:w.points) if(point.id==id) {
            point.x=wl_fixed_to_double(x); point.y=wl_fixed_to_double(y);
            w.finger(EventType::FingerMotion,id,point.x,point.y,false);
        }
    }
    static void touch_frame(void*,wl_touch*) {}
    static void touch_cancel(void* data,wl_touch*) {
        auto& w=*static_cast<Impl*>(data);
        for(const auto& point:w.points) w.finger(EventType::FingerCanceled,point.id,point.x,point.y,false);
        w.points.clear();
    }
    static void touch_shape(void*,wl_touch*,std::int32_t,wl_fixed_t,wl_fixed_t) {}
    static void touch_orientation(void*,wl_touch*,std::int32_t,wl_fixed_t) {}
    static constexpr wl_touch_listener touch_listener{touch_down,touch_up,touch_motion,touch_frame,touch_cancel,touch_shape,touch_orientation};

    // ---- keyboard: xkb keysyms and UTF-8 as SDL produced them -------------------
    bool shortcut_modifier() const {
        return state && (xkb_state_mod_name_is_active(state,XKB_MOD_NAME_CTRL,XKB_STATE_MODS_EFFECTIVE)>0 ||
                         xkb_state_mod_name_is_active(state,XKB_MOD_NAME_ALT,XKB_STATE_MODS_EFFECTIVE)>0 ||
                         xkb_state_mod_name_is_active(state,XKB_MOD_NAME_LOGO,XKB_STATE_MODS_EFFECTIVE)>0);
    }
    void load_compose() {
        // Dead keys only matter while typing, so the locale's table loads then, not at start.
        if(compose_loaded || !xkb) return;
        compose_loaded=true;
        const char* locale=nullptr;
        for(const char* name:{"LC_ALL","LC_CTYPE","LANG"}) if((locale=std::getenv(name)) && *locale) break;
        if(!locale || !*locale) locale="C";
        compose_table=xkb_compose_table_new_from_locale(xkb,locale,XKB_COMPOSE_COMPILE_NO_FLAGS);
        if(compose_table) compose=xkb_compose_state_new(compose_table,XKB_COMPOSE_STATE_NO_FLAGS);
    }
    bool key_text(std::uint32_t key,bool feed_compose,std::string& text,bool* handled,bool& composed) {
        if(!keyboard_focus || !state) return false;
        const xkb_keysym_t* syms=nullptr;
        const int count=xkb_state_key_get_syms(state,key+8,&syms);
        if(count<=0) return false;
        if(count>1) {
            const int size=xkb_state_key_get_utf8(state,key+8,nullptr,0);
            if(size<=0) return false;
            text.resize(size);
            if(xkb_state_key_get_utf8(state,key+8,text.data(),text.size()+1)==size) return true;
            text.clear();
            return false;
        }
        xkb_keysym_t sym=syms[0];
        if(feed_compose && text_active) load_compose();
        if(feed_compose && compose && xkb_compose_state_feed(compose,sym)==XKB_COMPOSE_FEED_ACCEPTED) {
            switch(xkb_compose_state_get_status(compose)) {
            case XKB_COMPOSE_COMPOSING: if(handled) *handled=true; return true;
            case XKB_COMPOSE_NOTHING: break;
            case XKB_COMPOSE_COMPOSED: {
                composed=true;
                const int size=xkb_compose_state_get_utf8(compose,nullptr,0);
                if(size>0) {
                    text.resize(size);
                    if(xkb_compose_state_get_utf8(compose,text.data(),text.size()+1)==size) return true;
                    text.clear();
                }
                sym=xkb_compose_state_get_one_sym(compose);
                break;
            }
            default: return false;
            }
        }
        char buffer[8]{};
        const int size=composed?xkb_keysym_to_utf8(sym,buffer,sizeof buffer)
                               :xkb_state_key_get_utf8(state,key+8,buffer,sizeof buffer);
        if(size<=0 || size>static_cast<int>(sizeof buffer)-1) return false;
        text=buffer;
        return true;
    }
    bool send_text(const char* text,bool ime=false) {
        // SDL_SendKeyboardText: only with focus and active text input, never control characters.
        if(!(ime?text_enabled:keyboard_focus) || !text_active || !text) return false;
        AppEvent event{EventType::Text};
        for(;*text;++text) {
            const auto c=static_cast<unsigned char>(*text);
            if(c>=0x20 && c!=0x7f) event.text+=*text;
        }
        if(event.text.empty()) return false;
        queue.push(std::move(event));
        return true;
    }
    void arm_repeat() {
        if(!repeat.down || repeat_rate<=0) return;
        itimerspec spec{};
        const double at=repeat.pressed+repeat.next;
        spec.it_value.tv_sec=static_cast<time_t>(at); spec.it_value.tv_nsec=static_cast<long>((at-std::floor(at))*1e9);
        if(spec.it_value.tv_sec==0 && spec.it_value.tv_nsec==0) spec.it_value.tv_nsec=1;
        timerfd_settime(repeat_fd,TFD_TIMER_ABSTIME,&spec,nullptr);
    }
    void stop_repeat() {
        if(!repeat.down) return;
        repeat.down=false;
        const itimerspec off{}; timerfd_settime(repeat_fd,0,&off,nullptr);
    }
    void repeat_due(double elapsed) {
        for(int count=0;count<4 && repeat.down && repeat_rate>0 && elapsed>=repeat.next;++count) {
            AppEvent event{EventType::KeyDown}; event.key=repeat.sym; queue.push(std::move(event));
            if(!repeat.text.empty() && !shortcut_modifier()) send_text(repeat.text.c_str());
            repeat.next+=1.0/repeat_rate;
        }
        if(repeat.down && repeat_rate>0 && repeat.next<=elapsed) repeat.next=elapsed+1.0/repeat_rate;
    }
    static void keymap_event(void* data,wl_keyboard*,std::uint32_t format,std::int32_t fd,std::uint32_t size) {
        auto& w=*static_cast<Impl*>(data);
        w.stop_repeat();
        if(format!=WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
            if(w.state) xkb_state_unref(w.state);
            if(w.keymap) xkb_keymap_unref(w.keymap);
            if(w.compose) xkb_compose_state_unref(w.compose);
            if(w.compose_table) xkb_compose_table_unref(w.compose_table);
            w.state=nullptr; w.keymap=nullptr; w.compose=nullptr;
            w.compose_table=nullptr; w.compose_loaded=false;
            close(fd); return;
        }
        if(!size || size>4u*1024*1024) { close(fd); return; }
        std::string text(size,'\0');
        for(std::size_t offset=0;offset<text.size();) {
            const auto n=pread(fd,text.data()+offset,text.size()-offset,static_cast<off_t>(offset));
            if(n<0 && errno==EINTR) continue;
            if(n<=0) { close(fd); return; }
            offset+=static_cast<std::size_t>(n);
        }
        close(fd);
        if(text.back()=='\0') text.pop_back();
        if(text.empty() || text.find('\0')!=std::string::npos) return;
        if(!w.xkb) w.xkb=xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_keymap* keymap=w.xkb?xkb_keymap_new_from_buffer(w.xkb,text.data(),text.size(),
            XKB_KEYMAP_FORMAT_TEXT_V1,XKB_KEYMAP_COMPILE_NO_FLAGS):nullptr;
        if(!keymap) return;
        if(w.state) xkb_state_unref(w.state);
        if(w.keymap) xkb_keymap_unref(w.keymap);
        w.keymap=keymap; w.state=xkb_state_new(keymap);
    }
    static void keyboard_enter(void* data,wl_keyboard*,std::uint32_t,wl_surface* surface,wl_array*) {
        auto& w=*static_cast<Impl*>(data);
        if(!surface || surface!=w.wsurface) return;
        w.keyboard_focus=true; w.update_text_input();
    }
    static void keyboard_leave(void* data,wl_keyboard*,std::uint32_t,wl_surface* surface) {
        auto& w=*static_cast<Impl*>(data);
        if(w.wsurface && surface!=w.wsurface) return;
        w.stop_repeat(); w.keyboard_focus=false; w.release_pressed_keys(); w.update_text_input();
    }
    static void key(void* data,wl_keyboard*,std::uint32_t serial,std::uint32_t time,std::uint32_t key,std::uint32_t state) {
        auto& w=*static_cast<Impl*>(data);
        if(!w.keyboard_focus || !w.wsurface) return;
        const bool down=state==WL_KEYBOARD_KEY_STATE_PRESSED;
        if(down) w.grab_serial=serial;
        std::string text; bool has_text=false,handled=false,composed=false;
        if(down) { if(w.text_active && !w.shortcut_modifier()) has_text=w.key_text(key,true,text,&handled,composed); }
        else if(w.repeat.down && w.repeat.key==key) {
            // Send the repeats that were due by the release, by the compositor's clock.
            w.repeat_due((time-w.repeat.time)/1000.0); w.stop_repeat();
        }
        AppEvent event{down?EventType::KeyDown:EventType::KeyUp};
        event.key=w.state?xkb_state_key_get_one_sym(w.state,key+8):XKB_KEY_NoSymbol;
        if(down) w.pressed_syms[key]=event.key;
        else if(auto pressed=w.pressed_syms.extract(key); !pressed.empty()) event.key=pressed.mapped();
        else return;
        w.queue.push(event);
        if(!down) return;
        if(has_text && !handled) w.send_text(text.c_str());
        if(w.keymap && (w.repeat_known || w.seat_version<4) && w.repeat_rate>0 && w.repeat_fd>=0 && xkb_keymap_key_repeats(w.keymap,key+8)) {
            w.repeat.down=true; w.repeat.key=key; w.repeat.sym=event.key; w.repeat.time=time;
            w.repeat.pressed=monotonic(); w.repeat.next=w.repeat_delay/1000.0;
            w.repeat.text=has_text && !handled?std::move(text):std::string{};
            w.repeat.composed=composed && has_text;
            w.repeat.text_suppressed=handled;
            w.arm_repeat();
        }
    }
    static void modifiers(void* data,wl_keyboard*,std::uint32_t,std::uint32_t depressed,std::uint32_t latched,std::uint32_t locked,std::uint32_t group) {
        auto& w=*static_cast<Impl*>(data);
        if(!w.state) return;
        if(w.repeat.down) w.repeat_due(monotonic()-w.repeat.pressed);
        xkb_state_update_mask(w.state,depressed,latched,locked,0,0,group);
        if(w.repeat.down && w.text_active && !w.repeat.composed && !w.repeat.text_suppressed) {
            // Keep repeat.sym fixed to the initial press so KeyDown/KeyUp remain paired; modifier changes update repeat text only.
            w.repeat.text.clear();
            if(!w.shortcut_modifier()) w.key_text(w.repeat.key,false,w.repeat.text,nullptr,w.repeat.composed);
        }
    }
    static void repeat_info(void* data,wl_keyboard*,std::int32_t rate,std::int32_t delay) {
        auto& w=*static_cast<Impl*>(data);
        w.repeat_rate=std::clamp(rate,0,1000); w.repeat_delay=delay; w.repeat_known=true;
        if(w.repeat_rate==0) w.stop_repeat();
    }
    static constexpr wl_keyboard_listener keyboard_listener{keymap_event,keyboard_enter,keyboard_leave,key,modifiers,repeat_info};

    // ---- text-input-v3, enabled exactly while focused and active (as SDL did) ----------
    void cursor_rectangle() {
        zwp_text_input_v3_set_cursor_rectangle(text_input,area.x,area.y,area.w,area.h);
        sent_area=area;
    }
    enum class TextChange { Cursor, Mode };
    void commit_text_input(TextChange change) {
        zwp_text_input_v3_commit(text_input);
        ++text_commit_serial;
        if(change==TextChange::Mode && text_enabled) text_enable_serial=text_commit_serial;
    }
    void set_preedit(const Preedit& value) {
        if(active_preedit.text==value.text && active_preedit.cursor_begin==value.cursor_begin &&
           active_preedit.cursor_end==value.cursor_end) return;
        active_preedit=value;
        push(EventType::Exposed);
    }
    void update_text_input(bool mode_changed=false) {
        if(text_enabled && text_focused && text_active && !mode_changed) return;
        pending_preedit={}; set_preedit({});
        if(mode_changed || !text_active) committed.clear();
        if(compose) xkb_compose_state_reset(compose);
        if(!text_input) return;
        if(text_enabled) {
            text_enabled=false; sent_area={};
            zwp_text_input_v3_disable(text_input); commit_text_input(TextChange::Mode);
        }
        if(text_focused && text_active) {
            zwp_text_input_v3_enable(text_input);
            text_enabled=true;
            if(text_sensitive)
                zwp_text_input_v3_set_content_type(text_input,ZWP_TEXT_INPUT_V3_CONTENT_HINT_SENSITIVE_DATA|
                    ZWP_TEXT_INPUT_V3_CONTENT_HINT_HIDDEN_TEXT,ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_PASSWORD);
            else
                zwp_text_input_v3_set_content_type(text_input,ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                    ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
            if(area.w>0 && area.h>0) cursor_rectangle();
            else sent_area={};
            commit_text_input(TextChange::Mode);
        }
    }
    void clear_text_focus() {
        pending_preedit={}; set_preedit({});
        text_focused=false; text_enabled=false; sent_area={}; committed.clear();
    }
    static void text_enter(void* data,zwp_text_input_v3*,wl_surface* surface) {
        auto& w=*static_cast<Impl*>(data);
        if(!surface || surface!=w.wsurface) return;
        w.text_focused=true; w.update_text_input();
    }
    static void text_leave(void* data,zwp_text_input_v3*,wl_surface* surface) {
        auto& w=*static_cast<Impl*>(data);
        if(!surface || surface!=w.wsurface) return;
        w.clear_text_focus(); w.update_text_input();
    }
    static void text_preedit(void* data,zwp_text_input_v3*,const char* text,std::int32_t begin,std::int32_t end) {
        auto& w=*static_cast<Impl*>(data);
        w.pending_preedit=w.text_enabled && !w.text_sensitive && text?Preedit{text,begin,end}:Preedit{};
    }
    static void text_commit(void* data,zwp_text_input_v3*,const char* text) { static_cast<Impl*>(data)->committed=text?text:""; }
    // We intentionally omit surrounding text, so the compositor's surrounding deletion requests are unused.
    static void text_delete(void*,zwp_text_input_v3*,std::uint32_t,std::uint32_t) {}
    static void text_done(void* data,zwp_text_input_v3*,std::uint32_t serial) {
        auto& w=*static_cast<Impl*>(data);
        // Discard delayed commits from a prior enable session (e.g. after switching between password and SSID fields) so characters never cross fields; cursor-only updates keep the same enable serial.
        if(!w.text_active || !w.text_enabled || static_cast<std::int32_t>(serial-w.text_enable_serial)<0) {
            w.committed.clear();
            w.pending_preedit={};
            return;
        }
        if(!w.committed.empty()) w.send_text(w.committed.c_str(),true);
        w.committed.clear();
        w.set_preedit(w.pending_preedit);
        w.pending_preedit={};
    }
    static zwp_text_input_v3_listener make_text_input_listener() {
        zwp_text_input_v3_listener result{};
        result.enter=text_enter; result.leave=text_leave; result.preedit_string=text_preedit;
        result.commit_string=text_commit; result.delete_surrounding_text=text_delete; result.done=text_done;
        return result;
    }
    static const zwp_text_input_v3_listener text_input_listener;
};
const wl_pointer_listener Window::Impl::pointer_listener=Window::Impl::make_pointer_listener();
const zwp_text_input_v3_listener Window::Impl::text_input_listener=Window::Impl::make_text_input_listener();

Window::Impl::~Impl() {
    for(auto& buffer:buffers) destroy(buffer);
    if(compose) xkb_compose_state_unref(compose);
    if(compose_table) xkb_compose_table_unref(compose_table);
    if(state) xkb_state_unref(state);
    if(keymap) xkb_keymap_unref(keymap);
    if(xkb) xkb_context_unref(xkb);
    if(repeat_fd>=0) close(repeat_fd);
    if(!display) return;
    if(token) xdg_activation_token_v1_destroy(token);
    if(text_input) zwp_text_input_v3_destroy(text_input);
    if(decoration) zxdg_toplevel_decoration_v1_destroy(decoration);
    if(toplevel) xdg_toplevel_destroy(toplevel);
    if(xsurface) xdg_surface_destroy(xsurface);
    if(wsurface) wl_surface_destroy(wsurface);
    if(keyboard) wl_keyboard_destroy(keyboard);
    if(pointer) wl_pointer_destroy(pointer);
    if(touch) wl_touch_destroy(touch);
    for(const auto& advertised:seats) release_seat(advertised.proxy);
    if(text_manager) zwp_text_input_manager_v3_destroy(text_manager);
    if(decorations) zxdg_decoration_manager_v1_destroy(decorations);
    if(activation) xdg_activation_v1_destroy(activation);
    if(wm_base) xdg_wm_base_destroy(wm_base);
    if(shm) wl_shm_destroy(shm);
    if(compositor) wl_compositor_destroy(compositor);
    for(auto& o:outputs) release(*o);
    if(registry) wl_registry_destroy(registry);
    wl_display_disconnect(display);
}

Window::Window(EventQueue& queue,bool hidden,int width,int height):impl_(std::make_unique<Impl>(queue,hidden,width,height)) {
    if(hidden) Impl::validate_offscreen(width,height);
    else impl_->connect();
}
Window::~Window()=default;
bool Window::offscreen() const { return impl_->offscreen; }
bool Window::mapped() const { return impl_->toplevel!=nullptr; }
bool Window::activated() const { return impl_->activated; }
void Window::size(int& width,int& height) const { width=impl_->width; height=impl_->height; }
void Window::resize(int width,int height) {
    if(!impl_->offscreen || !Impl::valid_offscreen(width,height)) return;
    impl_->width=impl_->configured_width=width; impl_->height=impl_->configured_height=height;
}
Canvas Window::canvas() { return impl_->canvas(); }
void Window::show() { if(!impl_->offscreen) impl_->map(); }
void Window::hide() { if(!impl_->offscreen) { impl_->stop_repeat(); impl_->unmap(); } }
void Window::raise() {
    auto& w=*impl_;
    if(!w.activation || !w.toplevel) return;
    if(w.token) xdg_activation_token_v1_destroy(w.token);
    w.token=xdg_activation_v1_get_activation_token(w.activation);
    if(!w.token) return;
    xdg_activation_token_v1_add_listener(w.token,&Impl::token_listener,&w);
    if(w.keyboard_focus) xdg_activation_token_v1_set_surface(w.token,w.wsurface);  // the requesting surface
    if(w.seat && w.grab_serial) xdg_activation_token_v1_set_serial(w.token,*w.grab_serial,w.seat);
    xdg_activation_token_v1_commit(w.token);
}
void Window::swap() {
    auto& w=*impl_;
    if(w.skip_frame) { w.skip_frame=false; w.current=-1; return; }
    // Never attach to an unmapped surface: get_xdg_surface on a surface with a buffer is fatal.
    if(w.offscreen || w.current<0 || !w.toplevel || !w.configured) { w.current=-1; return; }
    auto& b=w.buffers[w.current]; w.current=-1;
    if(b.width!=w.width || b.height!=w.height) { w.push(EventType::Exposed); return; }
    wl_surface_attach(w.wsurface,b.buffer,0,0);
    if(w.compositor_version>=4) wl_surface_damage_buffer(w.wsurface,0,0,b.width,b.height);
    else wl_surface_damage(w.wsurface,0,0,b.width,b.height);
    wl_surface_commit(w.wsurface);
    b.busy=true;
    wl_display_flush(w.display);
}
void Window::start_text_input(bool sensitive) {
    const bool changed=impl_->text_sensitive!=sensitive;
    if(impl_->text_active && !changed) return;
    impl_->repeat.text.clear(); impl_->repeat.text_suppressed=true;
    impl_->text_sensitive=sensitive;
    impl_->text_active=true; impl_->update_text_input(changed);
}
void Window::stop_text_input() {
    if(!impl_->text_active) return;
    impl_->repeat.text.clear(); impl_->repeat.text_suppressed=true;
    impl_->text_active=false; impl_->update_text_input();
}
bool Window::text_input_active() const { return impl_->text_active; }
const Preedit& Window::preedit() const { return impl_->active_preedit; }
void Window::set_text_input_area(const Area& requested) {
    auto& w=*impl_;
    const Area area=requested.w>0 && requested.h>0 ? requested : Area{};
    w.area=area;
    if(!w.text_input || !w.text_enabled) return;
    if(area.x==w.sent_area.x && area.y==w.sent_area.y && area.w==w.sent_area.w && area.h==w.sent_area.h) return;
    w.cursor_rectangle(); w.commit_text_input(Impl::TextChange::Cursor);
}
Area Window::text_input_area() const { return impl_->area; }
void Window::prepare(std::vector<pollfd>& fds) {
    auto& w=*impl_;
    if(!w.display) return;
    while(wl_display_prepare_read(w.display)!=0)
        if(wl_display_dispatch_pending(w.display)<0) { w.push(EventType::Quit); return; }  // fatal error
    w.prepared=true;
    short events=POLLIN;
    if(wl_display_flush(w.display)<0 && errno==EAGAIN) events|=POLLOUT;
    w.display_slot=fds.size(); fds.push_back({wl_display_get_fd(w.display),events,0});
    w.repeat_slot=fds.size(); fds.push_back({w.repeat_fd,POLLIN,0});
}
void Window::dispatch(const std::vector<pollfd>& fds) {
    auto& w=*impl_;
    if(!w.display || !w.prepared) return;
    w.prepared=false;
    const short ready=fds[w.display_slot].revents;
    if(ready&(POLLIN|POLLERR|POLLHUP)) { if(wl_display_read_events(w.display)<0) { w.push(EventType::Quit); return; } }
    else wl_display_cancel_read(w.display);
    if(ready&POLLOUT) wl_display_flush(w.display);
    if(wl_display_dispatch_pending(w.display)<0) { w.push(EventType::Quit); return; }  // compositor gone
    if(fds[w.repeat_slot].revents&POLLIN) {
        std::uint64_t expirations=0;
        if(read(w.repeat_fd,&expirations,sizeof expirations)>0 && w.repeat.down && w.repeat_rate>0) {
            w.repeat_due(monotonic()-w.repeat.pressed);
            if(w.repeat.down) w.arm_repeat();
        }
    }
}
} // namespace claw
