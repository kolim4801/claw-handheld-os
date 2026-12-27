#pragma once
#include "core.hpp"
#include <optional>
#include <string>
#include <vector>

namespace claw {
// Lanes: the LaneVertex sub-page of Wi-Fi (second Wi-Fi adapter and the two-link speed test).
enum class PanelKind { Wifi, Bluetooth, Cast, Lanes };
constexpr int panel_kind_count=4;
enum class PanelOperation { Refresh, Scan, Toggle, Connect, Disconnect, Forget };
struct PanelItem {
    std::string id,label,detail;
    bool connected=false,remembered=false,needs_secret=false;
    int links=0; // Wi-Fi cards connected to this network (bit 0 = Wi-Fi 1)
};
struct PanelSnapshot {
    PanelKind kind=PanelKind::Wifi;
    std::vector<PanelItem> items;
    std::string status,error;
    bool busy=false,enabled=true;
    int adapters=1; // Wi-Fi cards plugged in (1..3)
};
void wipe_secret(std::string& value) noexcept;
struct PanelRequest {
    PanelKind kind=PanelKind::Wifi;
    PanelOperation operation=PanelOperation::Refresh;
    std::string id,secret,name;
    int link=0; // Wi-Fi card 1..3, 0 = Wi-Fi 1
    PanelRequest()=default;
    PanelRequest(PanelKind,PanelOperation,std::string id,std::string&& secret,std::string name,int link=0);
    PanelRequest(PanelRequest&&) noexcept;
    PanelRequest& operator=(PanelRequest&&) noexcept;
    ~PanelRequest() { wipe_secret(secret); }
};
// Lanes: the Wi-Fi page's LaneVertex header button (header buttons come first, in order).
enum class PanelFocus { Back, Scan, Toggle, Lanes, List, Connect, Forget };
struct PanelOutcome {
    bool back=false,begin_secret=false,begin_manual=false,open_lanes=false;
    int link=0;      // the card begin_secret/begin_manual asks the password for
    int pick_card=0; // LaneVertex: choose the network of Wi-Fi card 1..3
    std::optional<PanelRequest> request;
};
// With several Wi-Fi cards, A on a network asks which card: Wi-Fi 1..n, then Cancel.
struct LinkChoice {
    bool active=false;
    int focus=0;
    bool manual=false;
};
struct PanelModel {
    PanelKind kind=PanelKind::Wifi;
    PanelFocus focus=PanelFocus::List;
    int item=0;
    bool awaiting_initial=true;
    PanelSnapshot data;
    LinkChoice choice;
    int card=0; // Wi-Fi page opened from LaneVertex to pick the network of one card (1..3)
    void update(PanelSnapshot snapshot);
    PanelOutcome input(Input input);
    // The Wi-Fi page's LaneVertex button (4th) comes back with a LaneVertex desktop build for Linux.
    static constexpr bool lanevertex_button=false;
    int header_buttons() const { return kind==PanelKind::Cast?2:(kind==PanelKind::Wifi && !card && lanevertex_button?4:3); }
    std::string choice_label(int index) const; // "Wi-Fi 2", "Disconnect 2" or "Cancel"
};
enum class EditFocus { Name, Secret, Connect, Cancel };
struct EditOutcome {
    bool close=false,show_keyboard=false;
    std::optional<PanelRequest> request;
};
struct PanelEdit {
    bool active=false,manual=false;
    PanelKind kind=PanelKind::Wifi; // the page whose network the password is for
    int link=0;                     // and the Wi-Fi card that joins it
    EditFocus focus=EditFocus::Secret;
    std::string id,name,secret,error;
    PanelEdit()=default;
    PanelEdit(const PanelEdit&)=delete;
    PanelEdit& operator=(const PanelEdit&)=delete;
    ~PanelEdit() { wipe_secret(secret); }
    void reset();
    void begin(const std::string& identity,bool other,PanelKind page=PanelKind::Wifi,int card=0);
    bool append(const std::string& value);
    bool erase();
    EditOutcome input(Input);
};
} // namespace claw
