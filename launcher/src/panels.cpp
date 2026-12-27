#include "panels.hpp"
#include <algorithm>
namespace claw {
void wipe_secret(std::string& value) noexcept {
    volatile char* bytes=value.data();
    for(std::size_t i=0;i<value.size();++i) bytes[i]=0;
    value.clear();
}
PanelRequest::PanelRequest(PanelKind page,PanelOperation op,std::string identity,std::string&& password,
                           std::string network,int card)
    :kind(page),operation(op),id(std::move(identity)),name(std::move(network)),link(card) {
    secret.swap(password);
}
PanelRequest::PanelRequest(PanelRequest&& other) noexcept {
    *this=std::move(other);
}
PanelRequest& PanelRequest::operator=(PanelRequest&& other) noexcept {
    if(this!=&other) {
        wipe_secret(secret);
        secret.swap(other.secret);
        kind=other.kind; operation=other.operation; link=other.link;
        id=std::move(other.id); name=std::move(other.name);
    }
    return *this;
}
void PanelEdit::reset() {
    wipe_secret(secret);
    active=false; manual=false; kind=PanelKind::Wifi; link=0; focus=EditFocus::Secret;
    id.clear(); name.clear(); error.clear();
}
void PanelEdit::begin(const std::string& identity,bool other,PanelKind page,int card) {
    reset();
    secret.reserve(1024); // Avoid reallocating plaintext or moving inline password bytes.
    active=true; manual=other; kind=page; link=card; id=identity;
    focus=other?EditFocus::Name:EditFocus::Secret;
}
bool PanelEdit::append(const std::string& value) {
    if(!active || (focus!=EditFocus::Name && focus!=EditFocus::Secret)) return false;
    auto& field=focus==EditFocus::Name?name:secret;
    const auto before=field.size();
    const std::size_t limit=focus==EditFocus::Name?32:1024;
    for(std::size_t i=0;i<value.size();) {
        const auto lead=static_cast<unsigned char>(value[i]);
        if(lead<0x20 || lead==0x7f || (lead>=0x80 && lead<0xc2) || lead>0xf4) { ++i; continue; }
        const std::size_t length=lead<0x80?1:lead<0xe0?2:lead<0xf0?3:4;
        if(length>value.size()-i || field.size()+length>limit) break;
        if(length>1) {
            const auto second=static_cast<unsigned char>(value[i+1]);
            bool valid=!(lead==0xe0 && second<0xa0) && !(lead==0xed && second>=0xa0) &&
                       !(lead==0xf0 && second<0x90) && !(lead==0xf4 && second>=0x90);
            for(std::size_t j=1;j<length;++j)
                if((value[i+j]&0xc0)!=0x80) valid=false;
            if(!valid) { ++i; continue; }
        }
        field.append(value,i,length);
        i+=length;
    }
    if(field.size()==before) return false;
    error.clear();
    return true;
}
bool PanelEdit::erase() {
    if(!active || (focus!=EditFocus::Name && focus!=EditFocus::Secret)) return false;
    auto& field=focus==EditFocus::Name?name:secret;
    if(field.empty()) return false;
    auto position=field.size()-1;
    while(position && (static_cast<unsigned char>(field[position])&0xc0)==0x80) --position;
    volatile char* bytes=field.data();
    for(auto i=position;i<field.size();++i) bytes[i]=0;
    field.resize(position); error.clear();
    return true;
}
EditOutcome PanelEdit::input(Input action) {
    EditOutcome result;
    if(!active) return result;
    if(action==Input::Back || action==Input::Home) { result.close=true; return result; }
    if(action==Input::Down) {
        if(focus==EditFocus::Name) focus=EditFocus::Secret;
        else if(focus==EditFocus::Secret) focus=EditFocus::Connect;
    } else if(action==Input::Up) {
        if(focus==EditFocus::Connect || focus==EditFocus::Cancel) focus=EditFocus::Secret;
        else if(focus==EditFocus::Secret && manual) focus=EditFocus::Name;
    } else if(action==Input::Right && focus==EditFocus::Connect) focus=EditFocus::Cancel;
    else if(action==Input::Left && focus==EditFocus::Cancel) focus=EditFocus::Connect;
    else if(action==Input::Accept) {
        if(focus==EditFocus::Cancel) result.close=true;
        else if(focus==EditFocus::Name || focus==EditFocus::Secret) result.show_keyboard=true;
        else if(manual && name.empty()) error="Enter network name";
        else if(!manual && secret.empty()) error="Enter password";
        else result.request.emplace(kind,PanelOperation::Connect,id,std::move(secret),name,link);
    }
    return result;
}
void PanelModel::update(PanelSnapshot snapshot) {
    const bool cancel_focused=choice.active && choice.focus==data.adapters;
    const std::string previous=item>=0 && static_cast<std::size_t>(item)<data.items.size()?data.items[item].id:"";
    data=std::move(snapshot); kind=data.kind;
    const auto found=std::find_if(data.items.begin(),data.items.end(),[&](const auto& value){return value.id==previous;});
    if(found!=data.items.end()) item=static_cast<int>(found-data.items.begin());
    else item=data.items.empty()?0:std::clamp(item,0,static_cast<int>(data.items.size())-1);
    if(data.items.empty()) {
        if(focus==PanelFocus::List || focus==PanelFocus::Connect || focus==PanelFocus::Forget ||
           (focus==PanelFocus::Toggle && header_buttons()<3) || (focus==PanelFocus::Lanes && header_buttons()<4))
            focus=PanelFocus::Back;
    } else if(awaiting_initial) { focus=PanelFocus::List; item=0; awaiting_initial=false; }
    else if(found==data.items.end() && (focus==PanelFocus::Connect || focus==PanelFocus::Forget))
        focus=PanelFocus::List;
    else if(focus==PanelFocus::Forget && (!data.items[item].remembered || kind==PanelKind::Cast)) focus=PanelFocus::Connect;
    // the network the card choice was for disappeared, or only one card is left
    if(choice.active && (found==data.items.end() || data.adapters<2 ||
       (choice.manual && (kind!=PanelKind::Wifi || card!=0 || found->id!="@other")))) choice=LinkChoice{};
    else if(cancel_focused) choice.focus=data.adapters;
}
std::string PanelModel::choice_label(int index) const {
    if(index>=data.adapters) return "Cancel";
    const bool on=!choice.manual && item>=0 && static_cast<std::size_t>(item)<data.items.size() && (data.items[item].links>>index&1);
    return (on?"Disconnect ":"Wi-Fi ")+std::to_string(index+1);
}
PanelOutcome PanelModel::input(Input input) {
    awaiting_initial=false;
    PanelOutcome result;
    const bool selected=!data.items.empty() && item>=0 && static_cast<std::size_t>(item)<data.items.size();
    if(choice.active) { // Wi-Fi 1..n, Cancel
        if(input==Input::Back || input==Input::Home) choice=LinkChoice{};
        else if(input==Input::Left || input==Input::Up) choice.focus=std::max(0,choice.focus-1);
        else if(input==Input::Right || input==Input::Down) choice.focus=std::min(data.adapters,choice.focus+1);
        else if(input==Input::Accept) {
            const int card=choice.focus+1;
            if(choice.focus>=data.adapters || !selected) { choice=LinkChoice{}; return result; }
            if(data.busy) return result;
            if(choice.manual) {
                choice=LinkChoice{};
                result.begin_manual=true;
                result.link=card;
                return result;
            }
            const auto& entry=data.items[item];
            choice=LinkChoice{};
            if(entry.links>>(card-1)&1) result.request=PanelRequest{kind,PanelOperation::Disconnect,entry.id,{},{},card};
            else if(entry.needs_secret) { result.begin_secret=true; result.link=card; }
            else result.request=PanelRequest{kind,PanelOperation::Connect,entry.id,{},{},card};
        }
        return result;
    }
    if(input==Input::Back || input==Input::Home) { result.back=true; return result; }
    const bool header=focus==PanelFocus::Back || focus==PanelFocus::Scan || focus==PanelFocus::Toggle || focus==PanelFocus::Lanes;
    if(input==Input::Left) {
        if(header) focus=focus==PanelFocus::Lanes?PanelFocus::Toggle:(focus==PanelFocus::Toggle?PanelFocus::Scan:PanelFocus::Back);
        else if(focus==PanelFocus::Connect || focus==PanelFocus::Forget) focus=PanelFocus::List;
    } else if(input==Input::Right) {
        if(header) {
            if(focus==PanelFocus::Back || kind==PanelKind::Cast) focus=PanelFocus::Scan;
            else if(focus==PanelFocus::Scan) focus=PanelFocus::Toggle;
            else if(header_buttons()==4) focus=PanelFocus::Lanes;
        }
        else if(focus==PanelFocus::List && selected) focus=PanelFocus::Connect;
    } else if(input==Input::Up) {
        if(focus==PanelFocus::List) { if(item>0) --item; else focus=PanelFocus::Back; }
        else if(focus==PanelFocus::Forget) focus=PanelFocus::Connect;
        else if(focus==PanelFocus::Connect) focus=kind==PanelKind::Cast?PanelFocus::Scan:PanelFocus::Toggle;
    } else if(input==Input::Down) {
        if(header && selected) focus=PanelFocus::List;
        else if(focus==PanelFocus::List && item+1<static_cast<int>(data.items.size())) ++item;
        else if(focus==PanelFocus::Connect && selected && data.items[item].remembered && kind!=PanelKind::Cast) focus=PanelFocus::Forget;
    } else if(input==Input::Accept) {
        if(focus==PanelFocus::Back) result.back=true;
        else if(focus==PanelFocus::Lanes) result.open_lanes=header_buttons()==4; // navigation: never blocked by busy
        else if(!data.busy) {
            if(focus==PanelFocus::Scan) result.request=PanelRequest{kind,PanelOperation::Scan,{},{},{}};
            else if(focus==PanelFocus::Toggle && kind!=PanelKind::Cast) result.request=PanelRequest{kind,PanelOperation::Toggle,{},{},{}};
            else if(selected) {
                const auto& entry=data.items[item];
                if(focus==PanelFocus::Forget) {
                    if(entry.remembered && kind!=PanelKind::Cast) result.request=PanelRequest{kind,PanelOperation::Forget,entry.id,{},{}};
                } else if(kind==PanelKind::Lanes && entry.id.size()==6 && entry.id.rfind("@link",0)==0 &&
                          entry.id[5]>='1' && entry.id[5]<='3') {
                    result.pick_card=entry.id[5]-'0'; // that card's network list, no reconnect
                } else if(kind==PanelKind::Wifi && card==0 && data.adapters>1)
                    choice=LinkChoice{true,0,entry.id=="@other"};
                else if(entry.id=="@other") { result.begin_manual=true; result.link=card; }
                else if(kind==PanelKind::Wifi && card>0) { // picking for one card: no popup
                    if(entry.links>>(card-1)&1) result.request=PanelRequest{kind,PanelOperation::Disconnect,entry.id,{},{},card};
                    else if(entry.needs_secret) { result.begin_secret=true; result.link=card; }
                    else result.request=PanelRequest{kind,PanelOperation::Connect,entry.id,{},{},card};
                }
                else if(!entry.connected && entry.needs_secret) result.begin_secret=true;
                else result.request=PanelRequest{kind,entry.connected?PanelOperation::Disconnect:PanelOperation::Connect,entry.id,{},{}};
            }
        }
    }
    return result;
}
} // namespace claw
