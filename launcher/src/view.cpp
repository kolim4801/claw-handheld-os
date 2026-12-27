#include "view.hpp"
#include <algorithm>
#include <malloc.h>
#include <cmath>
#include <stdexcept>

namespace claw {
namespace {
constexpr Color background{6,6,6,255},surface{13,11,9,255},selected_surface{39,31,21,255},
    foreground{242,235,222,255},focus{216,180,119,255},danger_color{168,69,59,255};
constexpr const char* names[]={"Games","Browser","AI","Wi-Fi","Bluetooth","Screencast"};
FRect rect(const Rect& r) { return {r.x,r.y,r.w,r.h}; }
void color(Renderer& r,Color c) { r.set_color(c); }
std::uint32_t codepoint(const std::string& value,std::size_t& position) {
    const auto first=static_cast<unsigned char>(value[position++]);
    if(first<0x80) return first;
    if(first<0xc2 || first>0xf4) return 0xfffd;
    const std::size_t count=first>=0xf0?3:(first>=0xe0?2:1);
    if(value.size()-position<count) return 0xfffd;
    std::uint32_t cp=first&((1u<<(6-count))-1);
    for(std::size_t i=0;i<count;++i) {
        const auto next=static_cast<unsigned char>(value[position+i]);
        if((next&0xc0)!=0x80) return 0xfffd;
        cp=(cp<<6)|(next&0x3f);
    }
    constexpr std::uint32_t minimum[]={0,0x80,0x800,0x10000};
    if(cp<minimum[count] || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff)) return 0xfffd;
    position+=count;
    return cp;
}
std::string password_mask(const std::string& value) {
    std::string masked;
    for(std::size_t i=0;i<value.size();) { (void)codepoint(value,i); masked+='*'; }
    return masked;
}
const char* panel_name(PanelKind kind) {
    return kind==PanelKind::Wifi?"Wi-Fi":(kind==PanelKind::Bluetooth?"Bluetooth":(kind==PanelKind::Lanes?"LaneVertex":"Screencast"));
}
std::string connection_action(const PanelItem& item,PanelKind kind,int adapters,int card) {
    if(kind==PanelKind::Cast) {
        if(item.id=="@restore") return "Restore";
        if(item.id=="@wired") return "Use display";
        if(item.id=="@stop") return "Stop";
    }
    if(kind==PanelKind::Lanes && item.id=="@test") return "Run test";
    if(kind==PanelKind::Lanes && item.id.rfind("@link",0)==0) return "Choose network";
    if(kind==PanelKind::Wifi && card>0 && item.id!="@other") return item.links>>(card-1)&1?"Disconnect":"Connect";
    if(kind==PanelKind::Wifi && adapters>1 && item.id!="@other") return "Choose Wi-Fi";
    if(item.id=="@other") return "Connect";
    return item.connected?"Disconnect":"Connect";
}
}
View::View(Renderer& renderer,const std::filesystem::path& root):renderer_(renderer) {
    font_=image(root/"assets/font.png",std::max(CLAW_FONT_ATLAS_WIDTH,CLAW_FONT_ATLAS_HEIGHT),ScaleMode::Linear);
    if(!font_) throw std::runtime_error("Font atlas missing");
    icons_=image(root/"assets/icons/menu.png",288,ScaleMode::Nearest);
    status_=image(root/"assets/icons/status.png",192,ScaleMode::Nearest);
    browser_icons_=image(root/"assets/icons/browser.png",288,ScaleMode::Nearest);
}
float View::measure(const std::string& value,int size) const {
    float width=0;
    for(std::size_t i=0;i<value.size();) {
        const auto cp=codepoint(value,i);
        width+=claw_font_find_glyph(cp==0x1e9e?'S':cp)->advance*(cp==0x1e9e?2:1);
    }
    return width*size/CLAW_FONT_NATIVE_SIZE;
}
std::string View::fit(std::string value,int size,int width,bool ellipsis) {
    if(measure(value,size)<=width) return value;
    const std::string suffix=ellipsis?"…":"";
    const float available=width-measure(suffix,size),scale=static_cast<float>(size)/CLAW_FONT_NATIVE_SIZE;
    float used=0; std::size_t end=0;
    for(std::size_t i=0;i<value.size();) {
        const auto cp=codepoint(value,i);
        const auto* glyph=claw_font_find_glyph(cp==0x1e9e?'S':cp);
        const float advance=glyph->advance*scale*(cp==0x1e9e?2:1);
        if(used+advance>available) break;
        used+=advance; end=i;
    }
    return available>=0?value.substr(0,end)+suffix:"";
}
std::vector<std::string> View::lines(const std::string& value,int size,int width,int count) {
    std::string remaining=value.substr(0,4096);
    std::replace(remaining.begin(),remaining.end(),'\n',' ');
    std::vector<std::string> result;
    for(int i=0;i<count && !remaining.empty();++i) {
        if(measure(remaining,size)<=width || i==count-1) { result.push_back(fit(remaining,size,width)); break; }
        auto part=fit(remaining,size,width,false);
        const auto space=part.find_last_of(' ');
        if(space!=std::string::npos && space>part.size()/2) part.resize(space);
        if(part.empty()) break;
        result.push_back(part); remaining.erase(0,part.size());
        const auto first=remaining.find_first_not_of(' ');
        remaining=first==std::string::npos?"":remaining.substr(first);
    }
    return result;
}
void View::text(const std::string& value,int size,float x,float y,float width,Color tint,int line_count,bool centered) {
    const float scale=static_cast<float>(size)/CLAW_FONT_NATIVE_SIZE;
    font_->color_mod(tint.r,tint.g,tint.b); font_->alpha_mod(tint.a);
    for(const auto& line_value:lines(value,size,static_cast<int>(width),line_count)) {
        auto found=text_.find(line_value);
        if(found==text_.end()) {
            if(text_.size()>=64) {
                const auto oldest=std::min_element(text_.begin(),text_.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
                text_.erase(oldest);
            }
            Text entry;
            for(std::size_t i=0;i<line_value.size();) {
                const auto cp=codepoint(line_value,i);
                const auto* glyph=claw_font_find_glyph(cp==0x1e9e?'S':cp);
                entry.glyphs.push_back(glyph); entry.width+=glyph->advance;
                if(cp==0x1e9e) { entry.glyphs.push_back(glyph); entry.width+=glyph->advance; }
            }
            found=text_.emplace(line_value,std::move(entry)).first;
        }
        auto& entry=found->second; entry.used=frame_;
        float cursor=x+(centered?(width-entry.width*scale)/2:0);
        for(const auto* glyph:entry.glyphs) {
            if(glyph->w && glyph->h) {
                const FRect source{static_cast<float>(glyph->x),static_cast<float>(glyph->y),
                    static_cast<float>(glyph->w),static_cast<float>(glyph->h)};
                const FRect target{cursor+glyph->bearing_x*scale,y+(CLAW_FONT_ASCENT+glyph->bearing_y)*scale,
                    glyph->w*scale,glyph->h*scale};
                renderer_.draw(*font_,&source,&target);
            }
            cursor+=glyph->advance*scale;
        }
        y+=CLAW_FONT_LINE_HEIGHT*scale;
    }
}
void View::line(float x1,float y1,float x2,float y2,Color tint) {
    color(renderer_,tint); renderer_.line(x1,y1,x2,y2);
}
void View::panel(const Rect& bounds,bool selected,bool) {
    auto r=rect(bounds); color(renderer_,selected?selected_surface:surface); renderer_.fill(&r);
}
std::unique_ptr<Texture> View::image(const std::filesystem::path& path,int max_size,ScaleMode mode) {
    std::error_code error;
    if(path.empty() || !std::filesystem::is_regular_file(path,error)) return nullptr;
    auto bitmap=load_image(path);
    if(bitmap.empty()) return nullptr;
    if(std::max(bitmap.w,bitmap.h)>max_size) {
        const double ratio=static_cast<double>(max_size)/std::max(bitmap.w,bitmap.h);
        bitmap=scale_image(bitmap,std::max(1,static_cast<int>(bitmap.w*ratio)),std::max(1,static_cast<int>(bitmap.h*ratio)));
    }
    return renderer_.texture(bitmap,mode);  // textures always blend
}
void View::selected_art(const std::string& path) {
    struct stat st{};
    std::optional<ArtworkStamp> stamp;
    if(!path.empty() && ::stat(path.c_str(),&st)==0)
        stamp.emplace(st.st_dev,st.st_ino,st.st_size,st.st_mtim.tv_sec,st.st_mtim.tv_nsec,
                      st.st_ctim.tv_sec,st.st_ctim.tv_nsec);
    if(path==artwork_path_ && stamp==artwork_stamp_ &&
       (!stamp || artwork_ || std::chrono::steady_clock::now()<artwork_retry_)) return;
    const bool released=artwork_ && path.empty();
    artwork_.reset(); artwork_path_=path; artwork_stamp_=stamp;
    if(stamp) artwork_=image(path,512,ScaleMode::Linear);
    if(stamp && !artwork_) artwork_retry_=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    if(released) malloc_trim(0);  // leaving Games: return the cover decoder's freed heap
}
void View::controller(const Rect& bounds) {
    if(icons_) {
        const FRect source{0,0,96,96},target=rect(bounds);
        renderer_.draw(*icons_,&source,&target);
    } else {
        const float x=bounds.x+8,y=bounds.y+bounds.h*.3f;
        color(renderer_,foreground); const FRect body{x,y,bounds.w-16,bounds.h*.4f}; renderer_.outline(body);
        line(x+8,y+body.h/2,x+24,y+body.h/2,focus); line(x+16,y+body.h/2-8,x+16,y+body.h/2+8,focus);
    }
}
void View::battery(const Layout& layout,const std::string& value) {
    const FRect target=rect(layout.battery_icon);
    int capacity=0;
    try { capacity=std::clamp(std::stoi(value),0,100); } catch(const std::exception&) {}
    const float scale=target.w/96;
    const FRect fill{target.x+18*scale,target.y+37*scale,52*scale*capacity/100,20*scale};
    color(renderer_,focus); if(capacity>0) renderer_.fill(&fill);
    if(status_) {
        const FRect source{0,0,96,96}; renderer_.draw(*status_,&source,&target);
    } else {
        color(renderer_,foreground); const FRect body{target.x+15*scale,target.y+34*scale,58*scale,26*scale};
        renderer_.outline(body); line(body.x+body.w,body.y+9,body.x+body.w+5,body.y+9,foreground);
    }
    const auto percent=value.find('%');
    const auto& label=layout.battery_text;
    text(percent==std::string::npos?"--":value.substr(0,percent+1),38,label.x,label.y,label.w,foreground);
    if(value.find("CHG")!=std::string::npos || value.find(" AC")!=std::string::npos || value.find("Charging")!=std::string::npos) {
        if(status_) {
            const FRect source{96,0,96,96},bolt=rect(layout.battery_bolt);
            renderer_.draw(*status_,&source,&bolt);
        } else {
            const auto& bolt=layout.battery_bolt;
            line(bolt.x+42*scale,bolt.y+10*scale,bolt.x+22*scale,bolt.y+50*scale,focus);
            line(bolt.x+22*scale,bolt.y+50*scale,bolt.x+48*scale,bolt.y+44*scale,focus);
            line(bolt.x+48*scale,bolt.y+44*scale,bolt.x+30*scale,bolt.y+86*scale,focus);
        }
    }
}
void View::icon(int index,const Rect& bounds,bool selected) {
    const FRect destination=rect(bounds);
    if(icons_) {
        const FRect source{static_cast<float>((index%3)*96),static_cast<float>((index/3)*96),96,96};
        renderer_.draw(*icons_,&source,&destination); return;
    }
    const auto tint=selected?focus:foreground;
    const float scale=destination.w/192,x=destination.x+32*scale,y=destination.y+32*scale;
    auto stroke=[&](float x1,float y1,float x2,float y2) { line(x+x1*scale,y+y1*scale,x+x2*scale,y+y2*scale,tint); };
    color(renderer_,tint);
    if(index==0) { controller({destination.x+16*scale,destination.y+16*scale,160*scale,160*scale}); }
    else if(index==1 || index==2) {
        const FRect body{x,y+15*scale,128*scale,100*scale}; renderer_.outline(body); stroke(0,36,128,36);
        if(index==1) {
            stroke(44,36,44,115); stroke(84,36,84,115); stroke(0,76,128,76);
        } else {
            stroke(20,56,40,76); stroke(40,76,20,96); stroke(54,96,86,96);
        }
    } else if(index==3) {
        for(int ring=0;ring<3;++ring) {
            const float radius=30+ring*25;
            for(int step=0;step<24;++step) {
                constexpr float quarter_turn=1.57079632679f;
                const float a=(-1.5f+step/24.f)*quarter_turn,b=(-1.5f+(step+1)/24.f)*quarter_turn;
                stroke(64+radius*std::cos(a),114+radius*std::sin(a),64+radius*std::cos(b),114+radius*std::sin(b));
            }
        }
        const FRect dot{x+60*scale,y+108*scale,8*scale,8*scale}; renderer_.fill(&dot);
    } else if(index==4) {
        stroke(64,8,64,120); stroke(64,8,100,38); stroke(100,38,28,96);
        stroke(28,30,100,90); stroke(100,90,64,120);
    } else {
        const FRect body{x+8*scale,y+20*scale,112*scale,82*scale}; renderer_.outline(body);
        stroke(40,120,88,120); stroke(64,102,64,120);
        stroke(26,80,64,42); stroke(64,42,64,67); stroke(64,42,39,42);
    }
}
void View::native_panel(const Layout& layout,const PanelModel& model) {
    const char* actions[]={"Back","Scan",model.data.enabled?"Turn off":"Turn on","LaneVertex"};
    const int action_count=model.header_buttons();
    for(int i=0;i<action_count;++i) {
        const auto& r=layout.panel_actions[i]; const bool selected=static_cast<int>(model.focus)==i;
        const int size=r.h>96?48:32;
        panel(r,selected); text(actions[i],size,r.x,r.y+(r.h-CLAW_FONT_LINE_HEIGHT*size/48.0f)/2,r.w,selected?focus:foreground,1,true);
    }
    const float title_x=model.data.items.empty()?(action_count>3?544:296):(action_count==2?544:(action_count==3?792:1040));
    const std::string title=model.kind==PanelKind::Wifi && model.card?"Wi-Fi "+std::to_string(model.card):panel_name(model.kind);
    text(title,48,title_x,28,layout.preview.x+layout.preview.w-title_x,foreground);
    for(std::size_t i=0;i<layout.rows.size();++i) {
        const int index=layout.first+static_cast<int>(i); const auto& r=layout.rows[i];
        const bool selected=index==model.item && model.focus==PanelFocus::List;
        panel(r,selected); const auto& item=model.data.items[index];
        const float text_y=r.y+(r.h-96)/2;
        text(item.label,38,r.x+24,text_y,r.w-48,selected?focus:foreground);
        text(item.detail,32,r.x+24,text_y+49,r.w-48,item.connected?focus:foreground);
    }
    const auto& right=layout.preview;
    if(model.item>=0 && static_cast<std::size_t>(model.item)<model.data.items.size()) {
        const auto& selected=model.data.items[model.item];
        text(selected.label,38,right.x+24,right.y+4,right.w-48,focus,2);
        text(selected.detail,32,right.x+24,right.y+116,right.w-48,foreground,2);
        const auto& button=layout.panel_connect; panel(button,model.focus==PanelFocus::Connect);
        text(connection_action(selected,model.kind,model.data.adapters,model.card),38,button.x,button.y+(button.h-CLAW_FONT_LINE_HEIGHT*38.0f/48)/2,button.w,model.focus==PanelFocus::Connect?focus:foreground,1,true);
        if(selected.remembered && model.kind!=PanelKind::Cast) {
            const auto& forget=layout.panel_forget; panel(forget,model.focus==PanelFocus::Forget);
            text("Forget",38,forget.x,forget.y+(forget.h-CLAW_FONT_LINE_HEIGHT*38.0f/48)/2,forget.w,model.focus==PanelFocus::Forget?focus:danger_color,1,true);
        }
    }
    const auto& feedback=layout.panel_feedback;
    const int feedback_lines=std::max(1,static_cast<int>(feedback.h/(CLAW_FONT_LINE_HEIGHT*32.0f/CLAW_FONT_NATIVE_SIZE)));
    if(!model.data.error.empty()) text(model.data.error,32,feedback.x,feedback.y,feedback.w,danger_color,feedback_lines);
    else text(model.data.status,32,feedback.x,feedback.y,feedback.w,focus,feedback_lines);
    if(model.choice.active && !layout.choices.empty() && model.item>=0 && static_cast<std::size_t>(model.item)<model.data.items.size()) {
        // Which Wi-Fi card joins the network: the power dialog's look, one button per plugged-in card.
        renderer_.set_blend(true);
        color(renderer_,Color{6,6,6,238}); renderer_.fill(nullptr);
        renderer_.set_blend(false);
        panel(layout.dialog);
        text(model.data.items[model.item].label,48,layout.dialog.x+48,layout.dialog.y+50,layout.dialog.w-96,foreground);
        text("Wi-Fi card",32,layout.dialog.x+48,layout.dialog.y+130,layout.dialog.w-96,foreground);
        for(std::size_t i=0;i<layout.choices.size();++i) {
            const auto& r=layout.choices[i]; const bool chosen=model.choice.focus==static_cast<int>(i);
            panel(r,chosen);
            text(model.choice_label(static_cast<int>(i)),38,r.x,r.y+30,r.w,chosen?focus:foreground,1,true);
        }
    }
}
void View::editor(const Layout& layout,const PanelEdit& edit) {
    renderer_.set_blend(true);
    color(renderer_,Color{6,6,6,238}); renderer_.fill(nullptr);
    renderer_.set_blend(false);
    text(edit.manual?"Other network":edit.id,48,layout.edit_title.x,layout.edit_title.y,layout.edit_title.w,foreground);
    auto field=[&](const Rect& r,const char* label,const std::string& value,EditFocus selected) {
        text(label,32,r.x,std::max(0.0f,r.y-40),r.w,focus); panel(r,edit.focus==selected);
        text(value,38,r.x+24,r.y+(r.h-CLAW_FONT_LINE_HEIGHT*38.0f/48)/2,r.w-48,foreground);
    };
    if(edit.manual) field(layout.edit_name,"SSID",edit.name,EditFocus::Name);
    field(layout.edit_secret,"Password",password_mask(edit.secret),EditFocus::Secret);
    panel(layout.edit_connect,edit.focus==EditFocus::Connect);
    text("Connect",38,layout.edit_connect.x,layout.edit_connect.y+(layout.edit_connect.h-CLAW_FONT_LINE_HEIGHT*38.0f/48)/2,layout.edit_connect.w,edit.focus==EditFocus::Connect?focus:foreground,1,true);
    panel(layout.edit_cancel,edit.focus==EditFocus::Cancel);
    text("Cancel",38,layout.edit_cancel.x,layout.edit_cancel.y+(layout.edit_cancel.h-CLAW_FONT_LINE_HEIGHT*38.0f/48)/2,layout.edit_cancel.w,edit.focus==EditFocus::Cancel?focus:foreground,1,true);
    text(edit.error,32,layout.edit_error.x,layout.edit_error.y,layout.edit_error.w,danger_color);
}
void View::draw(const Model& model,const Layout& layout,const Hardware& hardware,const std::vector<Game>& games,
                const std::string& error,const PanelModel* panel_model,const PanelEdit* edit) {
    ++frame_;
    if(last_page_!=model.page) { text_.clear(); last_page_=model.page; }
    color(renderer_,background); renderer_.clear();
    if(model.page==Page::Games) {
        panel(layout.back); text("Back",38,layout.back.x,layout.back.y+9,layout.back.w,foreground,1,true);
        text("Games",48,296,28,620,foreground);
        for(std::size_t i=0;i<layout.rows.size();++i) {
            const int index=layout.first+static_cast<int>(i); const auto& r=layout.rows[i];
            const bool selected=index==model.game;
            panel(r,selected); text(games[index].title,38,r.x+24,r.y+5,r.w-48,selected?focus:foreground,2);
        }
        if(games.empty()) text("No games installed",38,24,128,1100,foreground);
        selected_art(model.game>=0 && static_cast<std::size_t>(model.game)<games.size()?games[model.game].artwork:"");
        if(artwork_) {
            const float w=static_cast<float>(artwork_->width()),h=static_cast<float>(artwork_->height());
            const float scale=std::min(layout.preview.w/w,layout.preview.h/h);
            const FRect target{layout.preview.x+(layout.preview.w-w*scale)/2,layout.preview.y+(layout.preview.h-h*scale)/2,w*scale,h*scale};
            renderer_.draw(*artwork_,nullptr,&target);
        }
    } else if(model.page==Page::Wifi || model.page==Page::Bluetooth || model.page==Page::Cast || model.page==Page::Lanes) {
        selected_art(""); if(panel_model) native_panel(layout,*panel_model);
    } else if(model.page==Page::Browser) {
        selected_art("");
        panel(layout.back); text("Back",38,layout.back.x,layout.back.y+9,layout.back.w,foreground,1,true);
        text("Browser",48,296,28,340,foreground);
        const bool address=model.browser<0;
        panel(layout.browser_address,address);
        panel(layout.browser_open,address);
        const auto& a=layout.browser_address;
        const auto& o=layout.browser_open;
        text("Address / search",38,a.x+24,a.y+9,a.w-48,address?focus:foreground);
        text("Open",38,o.x,o.y+9,o.w,address?focus:foreground,1,true);
        constexpr const char* labels[browser_site_count]={"Prime Video","YouTube","GoodOldGames.dev","GitHub","Internet Archive","Wikipedia"};
        for(int i=0;i<browser_site_count;++i) {
            const auto& tile=layout.browser_sites[i];
            const bool selected=model.browser==i;
            panel(tile,selected);
            const float icon_size=std::min({192.0f,tile.w*.55f,tile.h*.48f});
            if(browser_icons_ && icon_size>=24) {
                // The two populated columns use 96-pixel sprites, displayed at up to 2x.
                constexpr float cell=96;
                const FRect source{i%2*cell,i/2*cell,cell,cell};
                const FRect target{tile.x+(tile.w-icon_size)/2,tile.y+(tile.h-icon_size)/2,icon_size,icon_size};
                renderer_.draw(*browser_icons_,&source,&target);
            }
            const int size=tile.h<190?32:48;
            const float label_y=tile.y+tile.h-(tile.h<190?44:78);
            text(labels[i],size,tile.x+12,label_y,tile.w-24,selected?focus:foreground,1,true);
        }
    } else if(model.page==Page::Ai) {
        selected_art("");
        panel(layout.back); text("Back",38,layout.back.x,layout.back.y+9,layout.back.w,foreground,1,true);
        text("AI",48,296,28,120,foreground);
        constexpr const char* cards[ai_card_count]={"AGY","Codex","Claude Code"};
        for(int i=0;i<ai_card_count;++i) {
            const auto& card=layout.ai[i];
            const bool selected=model.ai==i;
            panel(card,selected);
            float label_y=card.y+(card.h-CLAW_FONT_LINE_HEIGHT)/2;
            if(icons_ && icons_->height()>=288) {
                const float size=std::min({192.0f,card.w*.6f,card.h*.55f});
                constexpr float gap=24;
                const float logo_y=label_y-(size+gap)/2;
                icon(6+i,{card.x+(card.w-size)/2,logo_y,size,size},selected);
                label_y=logo_y+size+gap;
            }
            text(cards[i],48,card.x+12,label_y,card.w-24,selected?focus:foreground,1,true);
        }
    } else {
        selected_art("");
        for(int i=0;i<6;++i) {
            const auto& r=layout.home[i]; const bool selected=model.page==Page::Home && model.home==i;
            panel(r,selected); icon(i,layout.home_icons[i],selected);
            const auto& label=layout.home_labels[i];
            text(names[i],48,label.x,label.y,label.w,selected?focus:foreground,1,true);
        }
    }
    if(model.page==Page::Power || model.page==Page::Error) {
        renderer_.set_blend(true);
        color(renderer_,Color{6,6,6,238}); renderer_.fill(nullptr);
        renderer_.set_blend(false);
        panel(layout.dialog);
        if(model.page==Page::Power) {
            text("Power",48,layout.dialog.x+48,layout.dialog.y+50,layout.dialog.w-96,foreground);
            constexpr const char* choices[]={"Quit","Restart","Cancel","Terminal"};
            for(int i=0;i<4;++i) {
                const auto& r=layout.power[i]; panel(r,model.power==i,i==0);
                text(choices[i],38,r.x,r.y+30,r.w,model.power==i?focus:(i==0?danger_color:foreground),1,true);
            }
        } else {
            text(error.empty()?"Could not start app":error,38,layout.dialog.x+48,layout.dialog.y+50,layout.dialog.w-96,danger_color,3);
            panel(layout.close,true); text("Close",38,layout.close.x,layout.close.y+26,layout.close.w,focus,1,true);
        }
    }
    if(edit && edit->active) editor(layout,*edit);
    if(!edit || !edit->active) {
        battery(layout,hardware.battery);
        for(std::size_t i=0;i<std::min(layout.controllers.size(),hardware.controllers.size());++i) controller(layout.controllers[i]);
    }
    for(auto it=text_.begin();it!=text_.end();) {
        if(it->second.used!=frame_) it=text_.erase(it); else ++it;
    }
}
void View::capture(const std::filesystem::path& path) {
    const auto pixels=renderer_.read_pixels();
    if(pixels.empty()) throw std::runtime_error("Capture: pixels unreadable");
    if(!save_png(path,pixels)) throw std::runtime_error("Capture: could not write "+path.string());
}
std::size_t View::cache_bytes() const {
    std::size_t total=0;
    for(const auto* texture:{font_.get(),icons_.get(),browser_icons_.get(),status_.get(),artwork_.get()})
        if(texture) total+=static_cast<std::size_t>(texture->width())*texture->height()*4;
    return total;
}
} // namespace claw
