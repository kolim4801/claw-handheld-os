#include "input.hpp"
#include "panels.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
namespace claw {
bool built_in_controller(const ControllerIdentity& device) {
    return device.vendor==0x0db0 && device.product==0x1901 &&
        device.name=="Micro Star International Xbox360 Controller for Windows" &&
        device.path.find("/0000:00:14.0/usb3/3-2/3-2:1.0/")!=std::string::npos;
}
namespace {
bool direction(Input i) {
    return i==Input::Up || i==Input::Down || i==Input::Left || i==Input::Right;
}
std::optional<Input> axis_direction(int x,int y) {
    if(std::max(std::abs(x),std::abs(y))<18000) return {};
    if(std::abs(x)>std::abs(y)) return x>0?Input::Right:Input::Left;
    return y>0?Input::Down:Input::Up;
}
}
bool Rect::contains(float px, float py) const {
    return px>=x && py>=y && px<x+w && py<y+h;
}
std::optional<Hit> Layout::hit(Page page, float x, float y) const {
    if(editing) {
        if(manual && edit_name.contains(x,y)) return Hit{Target::EditName,0};
        if(edit_secret.contains(x,y)) return Hit{Target::EditSecret,0};
        if(edit_connect.contains(x,y)) return Hit{Target::EditConnect,0};
        if(edit_cancel.contains(x,y)) return Hit{Target::EditCancel,0};
    } else if(page==Page::Power) {
        for(int i=0;i<4;++i) if(power[i].contains(x,y)) return Hit{Target::Power,i};
    } else if(page==Page::Error) {
        if(close.contains(x,y)) return Hit{Target::Close,0};
    } else if(page==Page::Home) {
        for(int i=0;i<6;++i) if(home[i].contains(x,y)) return Hit{Target::Home,i};
    } else if(page==Page::Ai) {
        if(back.contains(x,y)) return Hit{Target::Back,0};
        for(int i=0;i<ai_card_count;++i) if(ai[i].contains(x,y)) return Hit{Target::Ai,i};
    } else if(page==Page::Browser) {
        if(back.contains(x,y)) return Hit{Target::Back,0};
        if(browser_address.contains(x,y) || browser_open.contains(x,y)) return Hit{Target::BrowserAddress,-1};
        for(int i=0;i<browser_site_count;++i)
            if(browser_sites[i].contains(x,y)) return Hit{Target::BrowserSite,i};
    } else if(page==Page::Games) {
        if(back.contains(x,y)) return Hit{Target::Back,0};
        for(std::size_t i=0;i<rows.size();++i)
            if(rows[i].contains(x,y)) return Hit{Target::Game,first+static_cast<int>(i)};
    } else if(!choices.empty()) { // the Wi-Fi card popup is modal
        for(std::size_t i=0;i<choices.size();++i) if(choices[i].contains(x,y)) return Hit{Target::Choice,static_cast<int>(i)};
    } else {
        for(int i=0;i<action_count;++i) if(panel_actions[i].contains(x,y)) return Hit{Target::PanelAction,i};
        for(std::size_t i=0;i<rows.size();++i)
            if(rows[i].contains(x,y)) return Hit{Target::PanelItem,first+static_cast<int>(i)};
        if(panel_connect.contains(x,y)) return Hit{Target::Connect,0};
        if(forget_button && panel_forget.contains(x,y)) return Hit{Target::Forget,0};
    }
    return {};
}
int visible_rows(float height) { return std::clamp(static_cast<int>((height-136)/96),6,8); }
double controller_poll_interval(double now,double last_input,bool repeating) {
    return repeating || now-last_input<.5?.008:.016;
}
Layout make_layout(float width, float height, int first, std::size_t games,const LayoutOptions& options) {
    Layout result;
    result.columns=width>=height*1.4f?3:2;
    // Scale all grids and controls together so fixed gaps never consume the tiles.
    const float viewport_width=width,viewport_height=height;
    width=std::max(width,600.0f);
    height=std::max(height,360.0f);
    constexpr float margin=24, gap=24;
    const float right=width-margin;
    const float available=right-margin;
    const int row_count=6/result.columns;
    const float tile_width=(available-gap*(result.columns-1))/result.columns;
    const float tile_height=(height-2*margin-gap*(row_count-1))/row_count;
    for(int i=0;i<6;++i) {
        const Rect r{margin+(i%result.columns)*(tile_width+gap),
            margin+(i/result.columns)*(tile_height+gap),tile_width,tile_height};
        result.home[i]=r;
        const float icon_size=std::min({r.w,r.h,r.h<400?128.0f:192.0f});
        result.home_icons[i]={r.x+(r.w-icon_size)/2,r.y+(r.h-icon_size)/2,icon_size,icon_size};
        result.home_labels[i]={r.x+20,r.y+r.h-78,r.w-40,57};
    }
    constexpr float cards_top=112;
    const float ai_width=(available-gap*(ai_card_count-1))/ai_card_count;
    const float ai_room=height-cards_top-margin;
    const float ai_height=std::min(ai_room,tile_height);
    for(int i=0;i<ai_card_count;++i)
        result.ai[i]={margin+i*(ai_width+gap),cards_top+(ai_room-ai_height)/2,ai_width,ai_height};
    // Battery status sits top right on every page; on Home that is inside the top-right tile.
    result.battery={right-24-272,margin+12,272,64};
    result.battery_icon={result.battery.x,result.battery.y,64,64};
    result.battery_text={result.battery.x+72,result.battery.y+9,128,46};
    result.battery_bolt={result.battery.x+208,result.battery.y,64,64};
    for(std::size_t i=0;i<result.controllers.size();++i)
        result.controllers[i]={result.battery.x-4-(i+1)*68.0f,result.battery.y,64,64};
    result.back={margin,margin,224,64};
    constexpr float browser_top=200;
    const float browser_height=(height-browser_top-margin-gap*(row_count-1))/row_count;
    for(int i=0;i<browser_site_count;++i)
        result.browser_sites[i]={margin+(i%result.columns)*(tile_width+gap),
            browser_top+(i/result.columns)*(browser_height+gap),tile_width,browser_height};
    result.browser_open={right-224,112,224,64};
    result.browser_address={margin,112,available-gap-224,64};
    result.action_count=std::clamp(options.action_count,2,4);
    constexpr float header_width=224;
    const float scale=std::min(1.0f,available/(result.action_count*(header_width+gap)-gap));
    for(int i=0;i<result.action_count;++i) {
        const float x=margin+i*(header_width+gap)*scale;
        result.panel_actions[i]={x,margin,std::min(header_width*scale,right-x),64};
    }
    const int capacity=visible_rows(height);
    result.first=library_first(std::max(0,first),std::max(0,first),games,capacity);
    const std::size_t count=games>static_cast<std::size_t>(result.first)?
        std::min<std::size_t>(capacity,games-static_cast<std::size_t>(result.first)):0;
    const float row_height=(height-112-margin)/(options.native_panel && count?count:capacity),list_width=available*.60f;
    for(std::size_t i=0;i<count;++i) result.rows.push_back({margin,112+row_height*static_cast<float>(i),list_width,row_height});
    result.preview={margin+list_width+gap,112,right-margin-list_width-gap,height-112-margin};
    result.panel_feedback={result.preview.x+24,height-112,result.preview.w-48,88};
    result.forget_button=options.forget_button;
    const float action_bottom=result.panel_feedback.y-gap;
    const bool paired=options.forget_button && action_bottom-320<2*96+gap;
    const float action_y=std::min(320.0f,action_bottom-64);
    const float action_height=action_bottom-action_y;
    const float connect_height=options.forget_button && !paired?(action_height-gap)/2:action_height;
    const float connect_width=paired?(result.preview.w-48-gap)/2:result.preview.w-48;
    result.panel_connect={result.preview.x+24,action_y,connect_width,connect_height};
    if(options.forget_button)
        result.panel_forget={result.preview.x+24+(paired?connect_width+gap:0),
            paired?action_y:action_y+connect_height+gap,connect_width,connect_height};
    if(options.native_panel && games==0) {
        const float action_width=options.cast?available:(available-gap)/2;
        result.panel_actions[1]={margin,112,action_width,height-248};
        if(!options.cast) result.panel_actions[2]={margin+action_width+gap,112,action_width,height-248};
        result.panel_feedback={margin,height-112,available,88};
    }
    const float dialog_scale=std::min(1.0f,height/576.0f);
    result.dialog={right*.14f,height*.25f,right*.72f,432*dialog_scale};
    const float inset=std::min(48.0f,result.dialog.w/15);
    const float button_gap=inset*2/3;
    auto dialog_button=[&](int i,int count) {
        const float w=(result.dialog.w-2*inset-(count-1)*button_gap)/count;
        return Rect{result.dialog.x+inset+i*(w+button_gap),result.dialog.y+230*dialog_scale,w,110*dialog_scale};
    };
    for(int i=0;i<4;++i) result.power[i]=dialog_button(i,4);
    const int choices=std::clamp(options.choices,0,4);
    for(int i=0;i<choices;++i) result.choices.push_back(dialog_button(i,choices));
    result.close={result.dialog.x+result.dialog.w/2-150,result.dialog.y+260*dialog_scale,300,100*dialog_scale};
    const float editor_height=options.editor_height>0 && viewport_height>0?
        std::min(options.editor_height,viewport_height)*(height/viewport_height):
        (height>360?std::max(96.0f,height-360):height);
    const bool compact=editor_height<620;
    result.edit_title={margin,compact?16.0f:24.0f,available,64};
    const float field_width=compact && options.manual_editor?(available-gap)/2:available;
    result.edit_name={margin,compact?124.0f:144.0f,field_width,compact?72.0f:104.0f};
    result.edit_secret={compact && options.manual_editor?margin+field_width+gap:margin,
        compact?124.0f:(options.manual_editor?312.0f:144.0f),field_width,compact?72.0f:(options.manual_editor?104.0f:144.0f)};
    const float button_y=compact?216.0f:(options.manual_editor?440.0f:312.0f);
    result.edit_error={margin,editor_height-(compact?40:44),available,38};
    const float button_height=result.edit_error.y-(compact?8:24)-button_y;
    result.edit_connect={margin,button_y,(available-gap)/2,button_height};
    result.edit_cancel={margin+(available+gap)/2,button_y,(available-gap)/2,button_height};
    if(editor_height<360) {
        // A short, wide output scales the fixed-height keyboard into more
        // logical pixels. Put the title beside the fields, preserving the
        // actual available height instead of expanding underneath the IME.
        const float title_width=available*.28f,field_x=margin+title_width+gap;
        const float fields_width=right-field_x,field_height=std::clamp(editor_height-224,48.0f,64.0f);
        const float controls_y=editor_height-142,field_y=controls_y-gap/3-field_height;
        const float field_width=options.manual_editor?(fields_width-gap)/2:fields_width;
        result.edit_title={margin,8,title_width,64};
        result.edit_name={field_x,field_y,field_width,field_height};
        result.edit_secret={options.manual_editor?field_x+field_width+gap:field_x,field_y,field_width,field_height};
        result.edit_connect.y=result.edit_cancel.y=controls_y;
        result.edit_connect.h=result.edit_cancel.h=96;
        result.edit_error.y=editor_height-38;
    }
    if(editor_height<240) {
        // Keep very short transformed viewports in one horizontal form band.
        // The feedback gets its own column when a bottom line no longer fits.
        const bool feedback_column=editor_height<140;
        const int columns=(options.manual_editor?5:4)+(feedback_column?1:0);
        const float cell=(available-gap*(columns-1))/columns;
        const float controls_y=feedback_column?0:editor_height-140;
        const float field_y=feedback_column?std::min(40.0f,editor_height/2):controls_y+40;
        const float field_height=std::min(48.0f,editor_height-field_y);
        result.edit_title={margin,feedback_column?0.0f:8.0f,cell,std::min(64.0f,editor_height)};
        result.edit_name={margin+cell+gap,field_y,cell,field_height};
        result.edit_secret={margin+(cell+gap)*(options.manual_editor?2:1),field_y,cell,field_height};
        result.edit_connect={margin+(cell+gap)*(options.manual_editor?3:2),controls_y,cell,std::min(96.0f,editor_height)};
        result.edit_cancel={margin+(cell+gap)*(options.manual_editor?4:3),controls_y,cell,std::min(96.0f,editor_height)};
        if(feedback_column) result.edit_error={margin+(cell+gap)*(columns-1),0,cell,std::min(38.0f,editor_height)};
    }
    if(width!=viewport_width || height!=viewport_height) {
        const float sx=viewport_width/width,sy=viewport_height/height;
        auto fit=[&](Rect& r) {
            if(r.w<=0 || r.h<=0) return; // Unused controls.
            r.x=std::clamp(r.x*sx,0.0f,std::max(0.0f,viewport_width-1));
            r.y=std::clamp(r.y*sy,0.0f,std::max(0.0f,viewport_height-1));
            r.w=std::min(std::max(1.0f,r.w*sx),viewport_width-r.x);
            r.h=std::min(std::max(1.0f,r.h*sy),viewport_height-r.y);
        };
        for(auto& r:result.home) fit(r);
        for(auto& r:result.home_icons) fit(r);
        for(auto& r:result.home_labels) fit(r);
        for(auto& r:result.controllers) fit(r);
        for(auto& r:result.ai) fit(r);
        for(auto& r:result.browser_sites) fit(r);
        for(auto* r:{&result.browser_address,&result.browser_open,&result.battery,
                     &result.battery_icon,&result.battery_text,&result.battery_bolt}) fit(*r);
        for(auto& r:result.rows) fit(r);
        for(auto& r:result.panel_actions) fit(r);
        for(auto& r:result.power) fit(r);
        for(auto& r:result.choices) fit(r);
        for(auto* r:{&result.back,&result.preview,&result.panel_feedback,&result.panel_connect,&result.panel_forget,
                     &result.dialog,&result.close,&result.edit_title,&result.edit_name,&result.edit_secret,
                     &result.edit_error,&result.edit_connect,&result.edit_cancel}) fit(*r);
    }
    return result;
}
int library_first(int selected, int first, std::size_t games, int rows) {
    if(games==0 || rows<=0) return 0;
    const int total=static_cast<int>(std::min<std::size_t>(games,std::numeric_limits<int>::max()));
    selected=std::clamp(selected,0,total-1);
    first=std::clamp(first,0,std::max(0,total-rows));
    if(selected<first) first=selected;
    if(selected>=first+rows) first=selected-rows+1;
    return first;
}
std::optional<Input> face_action(Face face, unsigned vendor) {
    if(face!=Face::South && face!=Face::East) return {};
    const bool accept=vendor==0x057e?face==Face::East:face==Face::South;
    return accept?Input::Accept:Input::Back;
}
void InputGate::maybe_arm() {
    if(!active_ || !awaiting_neutral_ || !physical_buttons_.empty()) return;
    for(const auto& button:held_) if(button.second) return;
    for(const auto& axis:axes_) if(axis.second) return;
    awaiting_neutral_=false;
}
void InputGate::synchronize_page(Page page) {
    if(!page_) { page_=page; return; }
    if(*page_==page) return;
    page_=page;
    pending_.clear(); repeating_.reset(); finger_.reset(); touch_target_.reset();
    awaiting_neutral_=true; maybe_arm();
}
void InputGate::cancel_accept() {
    for(auto it=pending_.begin();it!=pending_.end();) {
        if(it->first.second==Input::Accept) it=pending_.erase(it);
        else ++it;
    }
}
std::optional<Input> InputGate::button(int device, Input action, bool down, double now, const Layout& layout) {
    const Key key{device,action};
    const bool was_down=held_[key];
    held_[key]=down;
    if(down) {
        if(was_down || !active_ || awaiting_neutral_) return {};
        if(action!=Input::Accept) cancel_accept();
        if(direction(action)) {
            repeating_=key; repeat_at_=now+.33;
            return action;
        }
        pending_[key]=action==Input::Accept?Press{layout.focus_id,layout.selected_id,layout.selected_connected,
            layout.choice_links,layout.adapters,layout.choices.size(),layout.panel_enabled}:Press{};
    } else {
        const auto press=pending_.extract(key);
        const bool accepted=!press.empty() && was_down && active_ && !awaiting_neutral_ &&
            (action!=Input::Accept || (press.mapped().focus==layout.focus_id &&
                                       press.mapped().selected_id==layout.selected_id &&
                                       press.mapped().connected==layout.selected_connected &&
                                       press.mapped().enabled==layout.panel_enabled &&
                                       press.mapped().links==layout.choice_links &&
                                       press.mapped().adapters==layout.adapters &&
                                       press.mapped().choices==layout.choices.size()));
        if(repeating_==key) {
            repeating_.reset();
            for(const auto& [held,pressed]:held_) {
                if(!pressed || !direction(held.second)) continue;
                repeating_=held;
                repeat_at_=now+.13;
                break;
            }
        }
        maybe_arm();
        if(accepted) {
            if(action!=Input::Accept) cancel_accept();
            return action;
        }
    }
    return {};
}
Dispatch InputGate::handle(const Event& e, const Layout& layout, Page page) {
    Dispatch output;
    if(e.source==Source::Keyboard || e.source==Source::Mouse) return output;
    synchronize_page(page);
    if(e.source==Source::Button) output.action=button(e.device,e.action,e.down,e.time,layout);
    else if(e.source==Source::Axis) {
        const auto next=axis_direction(e.axis_x,e.axis_y);
        const auto previous=axes_[e.device];
        if(next==previous) return output;
        axes_[e.device]=next;
        if(previous) (void)button(-e.device-1,*previous,false,e.time,layout);
        if(next) output.action=button(-e.device-1,*next,true,e.time,layout);
        else maybe_arm();
    } else if(e.source==Source::Touch) {
        if(!active_ || awaiting_neutral_) return output;
        if(e.phase==FingerPhase::Down) {
            if(finger_) return output;
            if(const auto hit=layout.hit(page,e.x,e.y)) {
                cancel_accept();
                finger_=e.finger; touch_target_=hit; touch_x_=e.x; touch_y_=e.y; touch_rows_=0;
                touch_choice_count_=layout.choices.size();
                touch_choice_links_=layout.choice_links;
                touch_connected_=layout.selected_connected;
                touch_enabled_=layout.panel_enabled;
                touch_item_id_.reset();
                if(hit->target==Target::Connect || hit->target==Target::Forget || hit->target==Target::Choice)
                    touch_item_id_=layout.selected_id;
                else if(hit->target==Target::PanelItem && !layout.row_ids.empty()) {
                    const auto row=static_cast<std::size_t>(hit->index-layout.first);
                    if(row<layout.row_ids.size() && row<layout.row_states.size()) {
                        touch_item_id_=layout.row_ids[row];
                        touch_row_state_=layout.row_states[row];
                    } else touch_target_.reset();
                }
                touch_moved_=false; touch_scroll_=false;
                touch_list_=hit->target==Target::Game || hit->target==Target::PanelItem;
                touch_row_height_=layout.rows.empty()?1:layout.rows.front().h;
            }
        } else if(finger_==e.finger) {
            if(e.phase==FingerPhase::Cancel) { finger_.reset(); touch_target_.reset(); return output; }
            const float dx=std::abs(e.x-touch_x_),dy=std::abs(e.y-touch_y_);
            if(!touch_moved_ && std::max(dx,dy)>24) {
                touch_moved_=true; touch_target_.reset(); touch_scroll_=touch_list_ && dy>dx;
            }
            if(touch_scroll_) {
                const double distance=(static_cast<double>(touch_y_)-e.y)/touch_row_height_;
                if(std::isfinite(distance)) {
                    const int rows=static_cast<int>(std::clamp(std::round(distance),-1000000.0,1000000.0));
                    output.scroll=rows-touch_rows_; touch_rows_=rows;
                }
            }
            const auto current=layout.hit(page,e.x,e.y);
            if(!current || current!=touch_target_) touch_target_.reset();
            else if(current->target==Target::Choice && layout.choices.size()!=touch_choice_count_) touch_target_.reset();
            else if(current->target==Target::PanelAction && current->index==static_cast<int>(PanelFocus::Toggle) &&
                    layout.panel_enabled!=touch_enabled_) touch_target_.reset();
            else if(touch_item_id_ && current->target==Target::PanelItem) {
                const auto row=static_cast<std::size_t>(current->index-layout.first);
                if(row>=layout.row_ids.size() || layout.row_ids[row]!=*touch_item_id_ ||
                   row>=layout.row_states.size() || layout.row_states[row]!=touch_row_state_) touch_target_.reset();
            } else if(touch_item_id_ && (layout.selected_id!=*touch_item_id_ ||
                      layout.selected_connected!=touch_connected_ || layout.choice_links!=touch_choice_links_))
                touch_target_.reset();
            if(e.phase==FingerPhase::Up) {
                if(touch_target_ && current==touch_target_) output.hit=current;
                finger_.reset(); touch_target_.reset();
            }
        }
    }
    if(output.hit || output.scroll) cancel_accept();
    return output;
}
std::optional<Input> InputGate::repeat(double now, Page page) {
    synchronize_page(page);
    if(!active_ || awaiting_neutral_ || !repeating_ || now+1e-9<repeat_at_) return {};
    cancel_accept();
    repeat_at_=now+.13;
    return repeating_->second;
}
void InputGate::focus(bool active) {
    active_=active; awaiting_neutral_=true;
    held_.clear(); axes_.clear(); pending_.clear(); physical_buttons_.clear();
    repeating_.reset(); repeat_at_=0;
    finger_.reset(); touch_target_.reset();
}
bool InputGate::sync_button(int device,int code,bool down) {
    // Track physical controls even when a button has no mapped launcher action.
    if(!awaiting_neutral_) return false;
    if(down) physical_buttons_.emplace(device,code);
    else {
        // A button held through an ordinary page change still needs its mapped release.
        if(!physical_buttons_.erase({device,code})) return false;
        maybe_arm();
    }
    return true;
}
void InputGate::seed_axis(int device,int x,int y) {
    if(const auto direction=axis_direction(x,y)) axes_[device]=direction;
}
void InputGate::synchronize_neutral(bool neutral) {
    if(active_ && neutral) { held_.clear(); axes_.clear(); physical_buttons_.clear(); repeating_.reset(); awaiting_neutral_=false; }
}
std::optional<double> InputGate::next_repeat() const {
    if(active_ && !awaiting_neutral_ && repeating_) return repeat_at_;
    return {};
}
} // namespace claw
