#include "input.hpp"
#include "panels.hpp"
#include <cmath>
#include <iostream>
namespace {
int checks=0, failures=0;
void check(bool value, const char* text, int line) {
    ++checks;
    if (!value) { ++failures; std::cerr << "FAIL " << line << ": " << text << '\n'; }
}
#define CHECK(x) check(bool(x),#x,__LINE__)
bool overlap(const claw::Rect& a, const claw::Rect& b) {
    return a.x<b.x+b.w && b.x<a.x+a.w && a.y<b.y+b.h && b.y<a.y+a.h;
}
bool inside(const claw::Rect& inner,const claw::Rect& outer) {
    return inner.x>=outer.x && inner.y>=outer.y && inner.x+inner.w<=outer.x+outer.w+.01f && inner.y+inner.h<=outer.y+outer.h+.01f;
}
claw::Event button(claw::Input action, bool down, double time=0, int device=0) {
    claw::Event e; e.action=action; e.down=down; e.time=time; e.device=device; return e;
}
claw::Event finger(claw::FingerPhase phase, const claw::Rect& rect, std::int64_t id=1) {
    claw::Event e; e.source=claw::Source::Touch; e.phase=phase; e.finger=id;
    e.x=rect.x+rect.w/2; e.y=rect.y+rect.h/2; return e;
}
void geometry() {
    using namespace claw;
    auto l=make_layout(1920,1080,4,100);
    CHECK(l.columns==3);
    CHECK(l.rows.size()==8);
    CHECK(l.first==4);
    CHECK(l.battery.w>=224 && l.battery.h>=64);
    CHECK(l.home[2].x+l.home[2].w==1896);
    CHECK(l.home[0].y==24 && l.home[5].y+l.home[5].h==1056);
    CHECK(l.home[0].w==608);
    for (int i=0;i<6;++i) {
        const auto r=l.home[i];
        CHECK(r.w>=500 && r.h>=430);
        CHECK(r.x>=0 && r.y>=0 && r.x+r.w<=1920 && r.y+r.h<=1080);
        auto hit=l.hit(Page::Home,r.x+r.w/2,r.y+r.h/2);
        CHECK(hit && hit->target==Target::Home && hit->index==i);
        CHECK(r.contains(r.x,r.y));
        CHECK(!r.contains(r.x+r.w,r.y+r.h));
        for(int j=i+1;j<6;++j) CHECK(!overlap(r,l.home[j]));
    }
    for (std::size_t i=0;i<l.rows.size();++i) {
        const auto r=l.rows[i];
        auto hit=l.hit(Page::Games,r.x+r.w/2,r.y+r.h/2);
        CHECK(hit && hit->target==Target::Game && hit->index==4+int(i));
        CHECK(r.h>=88);
        CHECK(!overlap(r,l.preview) && !overlap(r,l.back));
    }
    CHECK(!l.hit(Page::Home,0,0));
    for(int i=0;i<4;++i) { // Quit, Restart, Cancel, Terminal
        CHECK(l.power[i].w>=260 && l.power[i].h>=90);
        auto hit=l.hit(Page::Power,l.power[i].x+2,l.power[i].y+2);
        CHECK(hit && hit->target==Target::Power && hit->index==i);
        for(int j=i+1;j<4;++j) CHECK(!overlap(l.power[i],l.power[j]));
        CHECK(l.power[i].x+l.power[i].w<=l.dialog.x+l.dialog.w);
    }
    CHECK(!l.hit(Page::Power,l.home[0].x,l.home[0].y));
    CHECK(make_layout(1080,1920,0,3).columns==2);
    CHECK(make_layout(1920,1080,0,0).rows.empty());
    CHECK(library_first(7,0,100)==0);
    CHECK(library_first(2,8,100)==2);
    CHECK(library_first(99,97,100)==92);
    CHECK(library_first(0,20,0)==0);
    const auto taller=make_layout(1920,1200,0,100);
    CHECK(taller.home[0].y==24 && taller.home[5].y+taller.home[5].h==1176);
    CHECK(taller.home[0].h>l.home[0].h);
    CHECK(taller.rows.size()==8 && taller.rows.back().y+taller.rows.back().h==1176);
    CHECK(taller.preview.x+taller.preview.w==1896);
    const auto wide=make_layout(1920,810,0,100);
    CHECK(wide.rows.size()==7);
    for(const auto& row:wide.rows) CHECK(row.h>=96);
    CHECK(library_first(7,0,100,static_cast<int>(wide.rows.size()))==1);
    for(const auto& icon:wide.controllers) {
        CHECK(icon.w>=64 && icon.h>=64);
        CHECK(inside(icon,wide.home[wide.columns-1]));
        CHECK(!overlap(icon,wide.battery) && !overlap(icon,wide.home_icons[wide.columns-1]));
    }
    const auto shorter=make_layout(1920,720,0,100);
    CHECK(shorter.rows.size()==6);
    CHECK(inside(shorter.controllers.back(),shorter.home[shorter.columns-1]));
}
void home_overlays_and_full_width() {
    using namespace claw;
    for(const auto& dimensions:{std::make_pair(1920,1200),std::make_pair(1920,1080),std::make_pair(1920,720),std::make_pair(1080,1920)}) {
        const auto l=make_layout(dimensions.first,dimensions.second,0,24);
        CHECK(l.home.back().x+l.home.back().w==dimensions.first-24);
        CHECK(l.preview.x+l.preview.w==dimensions.first-24);
        const int top_right=l.columns-1;
        CHECK(inside(l.battery,l.home[top_right]));
        CHECK(l.battery.x+l.battery.w==dimensions.first-48 && l.battery.y==36);
        CHECK(inside(l.battery_icon,l.battery) && inside(l.battery_text,l.battery) && inside(l.battery_bolt,l.battery));
        CHECK(!overlap(l.battery,l.home_icons[top_right]) && !overlap(l.battery,l.home_labels[top_right]));
        CHECK(!overlap(l.battery,l.back) && !overlap(l.battery,l.preview));
        for(const auto& row:l.rows) CHECK(!overlap(l.battery,row));
        const auto battery_hit=l.hit(Page::Home,l.battery.x+l.battery.w/2,l.battery.y+l.battery.h/2);
        CHECK(battery_hit && battery_hit->target==Target::Home && battery_hit->index==top_right);
        for(const auto& symbol:l.controllers) {
            CHECK(symbol.w>=64 && symbol.h>=64 && symbol.y==l.battery.y && !overlap(symbol,l.battery));
            CHECK(!overlap(symbol,l.back) && !overlap(symbol,l.preview));
            for(const auto& row:l.rows) CHECK(!overlap(symbol,row));
            // The launcher canvas is at least 1920 logical pixels wide (configure_canvas).
            if(dimensions.first<1920) continue;
            CHECK(!overlap(symbol,l.panel_actions[2]));
            CHECK(inside(symbol,l.home[top_right]));
            CHECK(!overlap(symbol,l.home_icons[top_right]) && !overlap(symbol,l.home_labels[top_right]));
            const auto hit=l.hit(Page::Home,symbol.x+symbol.w/2,symbol.y+symbol.h/2);
            CHECK(hit && hit->target==Target::Home && hit->index==top_right);
        }
        CHECK(l.panel_connect.h>=96 && l.panel_feedback.y+l.panel_feedback.h<=dimensions.second-24);
        CHECK(l.panel_connect.y+l.panel_connect.h+24==l.panel_feedback.y);
        CHECK(l.edit_connect.y+l.edit_connect.h<=dimensions.second-360);
        CHECK(l.edit_cancel.y+l.edit_cancel.h<=dimensions.second-360);
        CHECK(l.edit_error.y+l.edit_error.h<=dimensions.second-360);
        CHECK(!overlap(l.edit_name,l.edit_secret));
        LayoutOptions remembered; remembered.forget_button=true;
        const auto split=make_layout(dimensions.first,dimensions.second,0,24,remembered);
        CHECK(split.panel_connect.h>=96 && split.panel_forget.h>=96);
        CHECK(split.panel_forget.y+split.panel_forget.h+24==split.panel_feedback.y);
        CHECK(!overlap(split.panel_connect,split.panel_forget));
    }
    LayoutOptions empty; empty.native_panel=true;
    auto layout=make_layout(1920,1200,0,0,empty);
    CHECK(layout.panel_actions[1].h>900 && layout.panel_actions[2].h>900);
    CHECK(layout.panel_actions[2].x+layout.panel_actions[2].w==1896);
    CHECK(!overlap(layout.panel_actions[1],layout.panel_actions[2]));
    const auto hit=layout.hit(Page::Bluetooth,layout.panel_actions[2].x+12,layout.panel_actions[2].y+12);
    CHECK(hit && hit->target==Target::PanelAction && hit->index==2);
    for(const float budget:{288.0f,240.0f,180.0f,96.0f}) {
        LayoutOptions resized; resized.editor_height=budget;
        const auto small=make_layout(2304,720,0,24,resized);
        const Rect usable{0,0,2304,budget};
        CHECK(inside(small.edit_name,usable) && inside(small.edit_secret,usable));
        CHECK(inside(small.edit_connect,usable) && inside(small.edit_cancel,usable) && inside(small.edit_error,usable));
        CHECK(small.edit_connect.h>=96 && small.edit_cancel.h>=96);
        CHECK(!overlap(small.edit_title,small.edit_name) && !overlap(small.edit_title,small.edit_secret));
        CHECK(small.edit_name.y>=40 && small.edit_secret.y>=40);
    }
    LayoutOptions native; native.native_panel=true;
    for(const std::size_t count:{1u,2u,5u}) {
        const auto few=make_layout(1920,1200,0,count,native);
        CHECK(few.rows.size()==count);
        CHECK(few.rows.back().y+few.rows.back().h==1176);
    }
}
void release_and_focus() {
    using namespace claw;
    InputGate gate; auto l=make_layout(1920,1080,0,20); Model m;
    CHECK(!gate.handle(button(Input::Back,true),l,m.page).action);
    auto r=gate.handle(button(Input::Back,false),l,m.page);
    CHECK(r.action==Input::Back);
    if(r.action) m.input(*r.action);
    CHECK(m.page==Page::Power && m.power==2);
    CHECK(!gate.handle(button(Input::Back,false),l,m.page).action);
    CHECK(!gate.handle(button(Input::Accept,true),l,m.page).action);
    r=gate.handle(button(Input::Accept,false),l,m.page);
    CHECK(r.action==Input::Accept);
    if(r.action) CHECK(m.input(*r.action).effect==Effect::None);
    CHECK(m.page==Page::Home);
    gate.handle(button(Input::Accept,true),l,m.page);
    gate.focus(false); gate.focus(true);
    CHECK(!gate.handle(button(Input::Accept,false),l,m.page).action);
    CHECK(!gate.handle(button(Input::Accept,true),l,m.page).action);
    CHECK(gate.handle(button(Input::Accept,false),l,m.page).action==Input::Accept);
    gate.focus(false);
    CHECK(!gate.handle(button(Input::Right,true),l,m.page).action);
    gate.focus(true);
    CHECK(!gate.repeat(20));
    CHECK(!gate.handle(button(Input::Right,false),l,m.page).action);
    CHECK(gate.handle(button(Input::Right,true,21),l,m.page).action==Input::Right);
    CHECK(face_action(Face::East,0x057e)==Input::Accept);
    CHECK(face_action(Face::South,0x057e)==Input::Back);
    CHECK(face_action(Face::South,0x045e)==Input::Accept);
    CHECK(face_action(Face::East,0x045e)==Input::Back);
    CHECK(!face_action(Face::North,0x045e));
}
void ignored_and_repeats() {
    using namespace claw;
    InputGate gate; auto l=make_layout(1920,1080,0,20);
    auto e=button(Input::Accept,true); e.source=Source::Keyboard;
    CHECK(!gate.handle(e,l,Page::Home).action); e.down=false;
    CHECK(!gate.handle(e,l,Page::Home).action);
    e.source=Source::Mouse; CHECK(!gate.handle(e,l,Page::Home).action);
    CHECK(!gate.next_repeat());
    CHECK(gate.handle(button(Input::Down,true,1),l,Page::Home).action==Input::Down);
    CHECK(!gate.repeat(1.32)); CHECK(gate.repeat(1.33)==Input::Down);
    CHECK(!gate.repeat(1.45)); CHECK(gate.repeat(1.46)==Input::Down);
    CHECK(gate.repeat(9)==Input::Down); CHECK(!gate.repeat(9));
    CHECK(!gate.handle(button(Input::Down,false,9),l,Page::Home).action);
    CHECK(!gate.repeat(10));
    e={}; e.source=Source::Axis; e.axis_x=17000; e.time=11;
    CHECK(!gate.handle(e,l,Page::Home).action); CHECK(!gate.repeat(12));
    e.axis_x=22000; e.time=12;
    CHECK(gate.handle(e,l,Page::Home).action==Input::Right);
    e.axis_x=22500; e.time=12.05;
    CHECK(!gate.handle(e,l,Page::Home).action);
    CHECK(!gate.repeat(12.32)); CHECK(gate.repeat(12.33)==Input::Right);
    gate.focus(false); gate.focus(true);
    CHECK(!gate.handle(e,l,Page::Home).action); CHECK(!gate.repeat(20));
    e.axis_x=0; gate.handle(e,l,Page::Home);
    e.axis_y=-22000;
    CHECK(gate.handle(e,l,Page::Home).action==Input::Up);
    e.axis_y=0; gate.handle(e,l,Page::Home); CHECK(!gate.repeat(30));
}
void touch() {
    using namespace claw;
    InputGate gate; auto l=make_layout(1920,1080,4,20);
    CHECK(!gate.handle(finger(FingerPhase::Down,l.home[3]),l,Page::Home).hit);
    CHECK(!gate.handle(finger(FingerPhase::Down,l.home[5],2),l,Page::Home).hit);
    CHECK(!gate.handle(finger(FingerPhase::Up,l.home[5],2),l,Page::Home).hit);
    auto d=gate.handle(finger(FingerPhase::Up,l.home[3]),l,Page::Home);
    CHECK(d.hit && d.hit->target==Target::Home && d.hit->index==3);
    CHECK(!gate.handle(finger(FingerPhase::Up,l.home[3]),l,Page::Home).hit);
    gate.handle(finger(FingerPhase::Down,l.home[0]),l,Page::Home);
    CHECK(!gate.handle(finger(FingerPhase::Up,l.home[1]),l,Page::Home).hit);
    if (l.rows.size()>2) {
        gate.handle(finger(FingerPhase::Down,l.rows[2]),l,Page::Games);
        d=gate.handle(finger(FingerPhase::Up,l.rows[2]),l,Page::Games);
        CHECK(d.hit && d.hit->index==6);
    } else CHECK(l.rows.size()>2);
    gate.handle(finger(FingerPhase::Down,l.power[0]),l,Page::Power);
    gate.focus(false); gate.focus(true); gate.synchronize_neutral(true);
    CHECK(!gate.handle(finger(FingerPhase::Up,l.power[0]),l,Page::Power).hit);
    gate.handle(finger(FingerPhase::Down,l.back),l,Page::Games);
    d=gate.handle(finger(FingerPhase::Up,l.back),l,Page::Games);
    CHECK(d.hit && d.hit->target==Target::Back);
}
void page_transition_rearming() {
    using namespace claw;
    InputGate gate; auto l=make_layout(1920,1080,0,20); Model model;
    auto feed=[&](Input action,bool down) {
        const auto output=gate.handle(button(action,down),l,model.page);
        if(output.action) return model.input(*output.action);
        return Result{};
    };
    feed(Input::Accept,true);
    feed(Input::Back,true); feed(Input::Back,false);
    CHECK(model.page==Page::Power && model.power==2);
    feed(Input::Left,true); feed(Input::Left,false);
    CHECK(model.power==2);
    CHECK(feed(Input::Accept,false).effect==Effect::None);
    CHECK(model.page==Page::Power && model.power==2);
    feed(Input::Left,true); feed(Input::Left,false);
    feed(Input::Left,true); feed(Input::Left,false);
    CHECK(model.power==0);
    feed(Input::Accept,true);
    CHECK(feed(Input::Accept,false).effect==Effect::PowerOff);
    InputGate moving;
    CHECK(moving.handle(button(Input::Right,true,1),l,Page::Home).action==Input::Right);
    CHECK(!moving.repeat(5,Page::Power));
    CHECK(!moving.handle(button(Input::Right,false),l,Page::Power).action);
    CHECK(moving.handle(button(Input::Left,true),l,Page::Power).action==Input::Left);
}
void touch_scrolling() {
    using namespace claw;
    auto layout=make_layout(1920,1200,0,24); const auto row=layout.rows[5];
    InputGate gate;
    auto start=finger(FingerPhase::Down,row); gate.handle(start,layout,Page::Games);
    auto move=start; move.phase=FingerPhase::Move; move.y-=row.h*4;
    auto output=gate.handle(move,layout,Page::Games);
    CHECK(output.scroll==4 && !output.hit && !output.action);
    move.y-=row.h; CHECK(gate.handle(move,layout,Page::Games).scroll==1);
    auto second=move; second.finger=2; second.y-=row.h*4;
    CHECK(gate.handle(second,layout,Page::Games).scroll==0);
    move.phase=FingerPhase::Up; output=gate.handle(move,layout,Page::Games);
    CHECK(output.scroll==0 && !output.hit);
    start=finger(FingerPhase::Down,row); gate.handle(start,layout,Page::Games);
    move=start; move.phase=FingerPhase::Move; move.y-=28;
    CHECK(gate.handle(move,layout,Page::Games).scroll==0);
    start.phase=FingerPhase::Up; CHECK(!gate.handle(start,layout,Page::Games).hit);
    start=finger(FingerPhase::Down,row); gate.handle(start,layout,Page::Games);
    move=start; move.phase=FingerPhase::Move; move.x+=70;
    CHECK(gate.handle(move,layout,Page::Games).scroll==0);
    move.y-=row.h*4; CHECK(gate.handle(move,layout,Page::Games).scroll==0);
    move.phase=FingerPhase::Up; CHECK(!gate.handle(move,layout,Page::Games).hit);
    start=finger(FingerPhase::Down,row); gate.handle(start,layout,Page::Wifi);
    move=start; move.phase=FingerPhase::Move; move.y+=row.h*3;
    CHECK(gate.handle(move,layout,Page::Wifi).scroll==-3);
    move.phase=FingerPhase::Cancel; output=gate.handle(move,layout,Page::Wifi);
    CHECK(!output.hit && output.scroll==0);
    start.phase=FingerPhase::Up; CHECK(!gate.handle(start,layout,Page::Wifi).hit);
    start=finger(FingerPhase::Down,layout.back); gate.handle(start,layout,Page::Games);
    move=start; move.phase=FingerPhase::Move; move.y-=28;
    CHECK(gate.handle(move,layout,Page::Games).scroll==0);
    start.phase=FingerPhase::Up; CHECK(!gate.handle(start,layout,Page::Games).hit);
    start=finger(FingerPhase::Down,row); gate.handle(start,layout,Page::Games);
    move=start; move.phase=FingerPhase::Move; move.y-=row.h*4;
    gate.focus(false); gate.focus(true); gate.synchronize_neutral(true);
    CHECK(gate.handle(move,layout,Page::Games).scroll==0);
}
void connected_status() {
    using namespace claw;
    const std::string internal="/sys/devices/pci0000:00/0000:00:14.0/usb3/3-2/3-2:1.0/input/input13";
    CHECK(built_in_controller({0x0db0,0x1901,"Micro Star International Xbox360 Controller for Windows",internal}));
    CHECK(!built_in_controller({0x045e,0x028e,"Xbox 360 Controller",internal}));
    CHECK(!built_in_controller({0x0db0,0x1901,"Micro Star International Xbox360 Controller for Windows","/sys/devices/pci0000:00/0000:00:14.0/usb3/3-3/3-3:1.0/input/input14"}));
    CHECK(!built_in_controller({0x0db0,0x1901,"External Controller",internal}));
    CHECK(!built_in_controller({0x0db0,0x1901,"Micro Star International Xbox360 Controller for Windows",""}));
    const auto layout=make_layout(1920,1080,0,100);
    for(std::size_t i=0;i<layout.controllers.size();++i) {
        const auto r=layout.controllers[i]; CHECK(r.w>=64 && r.h>=64);
        CHECK(!overlap(r,layout.battery));
        CHECK(!overlap(r,layout.home[0]));
        if(i) CHECK(!overlap(r,layout.controllers[i-1]));
    }
    for(int i=0;i<3;++i) {
        const auto r=layout.panel_actions[i];
        const auto hit=layout.hit(Page::Wifi,r.x+r.w/2,r.y+r.h/2);
        CHECK(hit && hit->target==Target::PanelAction && hit->index==i);
    }
}
void controller_polling() {
    using namespace claw;
    CHECK(controller_poll_interval(10,0,false)==.016);
    CHECK(controller_poll_interval(10,9.501,false)==.008);
    CHECK(controller_poll_interval(10,9.5,false)==.016);
    CHECK(controller_poll_interval(10,0,true)==.008);
    CHECK(controller_poll_interval(10,10,false)==.008);
}
void panel_navigation() {
    using namespace claw;
    PanelModel loading; PanelSnapshot empty; empty.busy=true; loading.update(empty);
    CHECK(loading.focus==PanelFocus::Back);
    empty.busy=false; empty.items={{"first","First","",false,false,false}}; loading.update(empty);
    CHECK(loading.focus==PanelFocus::List && loading.item==0);
    PanelModel p;
    PanelSnapshot data; data.kind=PanelKind::Wifi;
    data.items={{"one","Studio","WPA2",false,false,true},{"two","Home","Connected",true,true,false},
        {"@other","Other network","",false,false,true}};
    p.update(data);
    CHECK(p.input(Input::Accept).begin_secret);
    p.input(Input::Down); CHECK(p.item==1);
    auto action=p.input(Input::Accept);
    CHECK(action.request && action.request->operation==PanelOperation::Disconnect && action.request->id=="two");
    p.input(Input::Right); CHECK(p.focus==PanelFocus::Connect);
    p.input(Input::Down); CHECK(p.focus==PanelFocus::Forget);
    action=p.input(Input::Accept); CHECK(action.request && action.request->operation==PanelOperation::Forget);
    p.input(Input::Left); CHECK(p.focus==PanelFocus::List);
    p.input(Input::Down); CHECK(p.input(Input::Accept).begin_manual);
    p.item=0; p.input(Input::Up); CHECK(p.focus==PanelFocus::Back);
    p.input(Input::Right); CHECK(p.focus==PanelFocus::Scan);
    action=p.input(Input::Accept); CHECK(action.request && action.request->operation==PanelOperation::Scan);
    p.input(Input::Right); CHECK(p.focus==PanelFocus::Toggle);
    action=p.input(Input::Accept); CHECK(action.request && action.request->operation==PanelOperation::Toggle);
    data.busy=true; p.update(data); CHECK(!p.input(Input::Accept).request);
    CHECK(p.input(Input::Back).back);
    p.focus=PanelFocus::List; p.item=2;
    data.busy=false; data.items={{"two","Home","Connected",true,true,false}}; p.update(data);
    CHECK(p.item==0);
    p.focus=PanelFocus::Forget;
    data.items.clear(); p.update(data);
    CHECK(p.item==0 && p.focus==PanelFocus::Back);
    CHECK(p.input(Input::Accept).back);
    data.kind=PanelKind::Cast; data.items={{"@restore","Handheld screen","",false,true,false}};
    p.update(data); p.focus=PanelFocus::Scan;
    p.input(Input::Right); CHECK(p.focus==PanelFocus::Scan);
    p.focus=PanelFocus::Connect; p.input(Input::Down); CHECK(p.focus==PanelFocus::Connect);
    // no LaneVertex header button until there is a LaneVertex desktop build for Linux
    PanelModel wifi; PanelSnapshot one_card; one_card.kind=PanelKind::Wifi;
    one_card.items={{"Studio","Studio","SECURE",false,false,true},{"Home","Home","CONNECTED",true,true,false}};
    wifi.update(one_card); CHECK(wifi.header_buttons()==3);
    wifi.focus=PanelFocus::Back; wifi.input(Input::Right); wifi.input(Input::Right); wifi.input(Input::Right);
    CHECK(wifi.focus==PanelFocus::Toggle);
    auto opened=wifi.input(Input::Accept); CHECK(!opened.open_lanes && opened.request);
    // one card: A connects at once, as before
    wifi.focus=PanelFocus::List; wifi.item=0; CHECK(wifi.input(Input::Accept).begin_secret && !wifi.choice.active);
    // other pages keep three (Screencast two) header buttons
    PanelModel bluetooth; PanelSnapshot bt; bt.kind=PanelKind::Bluetooth; bt.items={{"pad","Pad","",false,true,false}};
    bluetooth.update(bt); bluetooth.focus=PanelFocus::Toggle; bluetooth.input(Input::Right);
    CHECK(bluetooth.focus==PanelFocus::Toggle && bluetooth.header_buttons()==3 && !bluetooth.input(Input::Accept).open_lanes);
    // two cards: A asks which card, one button per plugged-in card plus Cancel
    PanelSnapshot two=one_card; two.adapters=2; two.items[1].links=1; wifi.update(two);
    wifi.focus=PanelFocus::List; wifi.item=0;
    auto asked=wifi.input(Input::Accept); CHECK(!asked.request && !asked.begin_secret && wifi.choice.active && wifi.choice.focus==0);
    CHECK(wifi.choice_label(0)=="Wi-Fi 1" && wifi.choice_label(1)=="Wi-Fi 2" && wifi.choice_label(2)=="Cancel");
    wifi.input(Input::Right); wifi.input(Input::Right); wifi.input(Input::Right); CHECK(wifi.choice.focus==2);
    CHECK(!wifi.input(Input::Accept).request && !wifi.choice.active); // Cancel
    wifi.input(Input::Accept); wifi.input(Input::Right); // Wi-Fi 2 needs the password: the editor for card 2
    asked=wifi.input(Input::Accept); CHECK(asked.begin_secret && asked.link==2 && !wifi.choice.active);
    wifi.item=1; wifi.input(Input::Accept); // connected on Wi-Fi 1: that card disconnects, Wi-Fi 2 joins
    CHECK(wifi.choice_label(0)=="Disconnect 1" && wifi.choice_label(1)=="Wi-Fi 2");
    asked=wifi.input(Input::Accept);
    CHECK(asked.request && asked.request->operation==PanelOperation::Disconnect && asked.request->link==1 && asked.request->id=="Home");
    wifi.input(Input::Accept); wifi.input(Input::Down); asked=wifi.input(Input::Accept);
    CHECK(asked.request && asked.request->operation==PanelOperation::Connect && asked.request->link==2 &&
          asked.request->kind==PanelKind::Wifi);
    wifi.input(Input::Accept); CHECK(wifi.choice.active); CHECK(!wifi.input(Input::Back).back && !wifi.choice.active);
    wifi.input(Input::Accept); two.adapters=1; wifi.update(two); CHECK(!wifi.choice.active); // the adapter was unplugged
    // the LaneVertex page: Run test, then one row per plugged-in card
    PanelModel lanes; PanelSnapshot page; page.kind=PanelKind::Lanes;
    page.items={{"@test","Speed test","",false,false,false},{"@link1","Wi-Fi 1","Home  /  55%",true,false,false}};
    lanes.update(page); action=lanes.input(Input::Accept);
    CHECK(action.request && action.request->kind==PanelKind::Lanes && action.request->operation==PanelOperation::Connect &&
          action.request->id=="@test" && !lanes.choice.active);
    lanes.input(Input::Down); action=lanes.input(Input::Accept); // a card row opens that card's network list
    CHECK(action.pick_card==1 && !action.request);
    // the network list of one card: A connects that card, no popup, no reconnect of the old hotspot
    PanelModel pick; pick.card=2; PanelSnapshot list=two; list.adapters=2; pick.update(list);
    CHECK(pick.header_buttons()==3);
    pick.focus=PanelFocus::List; pick.item=1; asked=pick.input(Input::Accept); // Home: on Wi-Fi 1 only
    CHECK(asked.request && asked.request->operation==PanelOperation::Connect && asked.request->link==2 && !pick.choice.active);
    pick.item=0; asked=pick.input(Input::Accept); CHECK(asked.begin_secret && asked.link==2);
    list.items[1].links=3; pick.update(list); pick.item=1; asked=pick.input(Input::Accept);
    CHECK(asked.request && asked.request->operation==PanelOperation::Disconnect && asked.request->link==2);
    lanes.focus=PanelFocus::Back; lanes.input(Input::Right); lanes.input(Input::Right); lanes.input(Input::Right);
    CHECK(lanes.focus==PanelFocus::Toggle);
    CHECK(lanes.input(Input::Back).back);
}
void panel_editing() {
    using namespace claw;
    PanelEdit edit; edit.append("ignored"); CHECK(edit.secret.empty());
    edit.begin("Saved network",false); CHECK(edit.active && !edit.manual && edit.focus==EditFocus::Secret);
    edit.append("ä🙂"); CHECK(edit.secret=="ä🙂");
    edit.erase(); CHECK(edit.secret=="ä");
    CHECK(edit.input(Input::Accept).show_keyboard);
    edit.input(Input::Down); CHECK(edit.focus==EditFocus::Connect);
    auto action=edit.input(Input::Accept);
    CHECK(action.request && action.request->id=="Saved network" && action.request->secret=="ä");
    edit.begin("@other",true); CHECK(edit.manual && edit.focus==EditFocus::Name && edit.secret.empty());
    edit.append("Hidden LAN"); edit.input(Input::Down); CHECK(edit.focus==EditFocus::Secret);
    edit.append("pass\nword"); CHECK(edit.secret=="password");
    edit.input(Input::Down); action=edit.input(Input::Accept);
    CHECK(action.request && action.request->name=="Hidden LAN" && action.request->id=="@other");
    edit.begin("@other",true); edit.focus=EditFocus::Connect;
    CHECK(!edit.input(Input::Accept).request && !edit.error.empty());
    CHECK(edit.input(Input::Back).close);
    // a password for the network Wi-Fi 2 joins is sent for that card
    edit.begin("Studio",false,PanelKind::Wifi,2); edit.append("secret"); edit.focus=EditFocus::Connect;
    action=edit.input(Input::Accept);
    CHECK(action.request && action.request->kind==PanelKind::Wifi && action.request->id=="Studio" && action.request->link==2);
    auto layout=make_layout(1920,1080,0,100); layout.editing=true; layout.manual=true;
    for(const auto& entry:{std::make_pair(layout.edit_name,Target::EditName),std::make_pair(layout.edit_secret,Target::EditSecret),
        std::make_pair(layout.edit_connect,Target::EditConnect),std::make_pair(layout.edit_cancel,Target::EditCancel)}) {
        const auto hit=layout.hit(Page::Wifi,entry.first.x+2,entry.first.y+2);
        CHECK(hit && hit->target==entry.second);
    }
    CHECK(!layout.hit(Page::Wifi,layout.rows.back().x+2,layout.rows.back().y+2));
    layout.manual=false; CHECK(!layout.hit(Page::Wifi,layout.edit_name.x+2,layout.edit_name.y+2));
}
}
int main() { geometry(); home_overlays_and_full_width(); release_and_focus(); ignored_and_repeats(); touch(); touch_scrolling(); page_transition_rearming(); panel_navigation(); panel_editing(); connected_status(); controller_polling();
    std::cout<<checks<<" UI checks, "<<failures<<" failures\n";
    return failures?1:0;
}
