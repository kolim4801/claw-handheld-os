#pragma once
#include "core.hpp"
#include <array>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace claw {
struct Rect {
    float x=0, y=0, w=0, h=0;
    bool contains(float px, float py) const;
};
enum class Target { Home, Game, Ai, BrowserSite, BrowserAddress, Back, Power, Close, PanelItem, PanelAction, Connect, Forget,
    EditName,EditSecret,EditConnect,EditCancel,Choice };
struct Hit {
    Target target=Target::Home;
    int index=0;
    bool operator==(const Hit& other) const { return target==other.target && index==other.index; }
    bool operator!=(const Hit& other) const { return !(*this==other); }
};
struct Layout {
    Rect battery;
    Rect battery_icon,battery_text,battery_bolt;
    std::array<Rect,4> controllers{}; // right to left, beside the battery
    std::array<Rect,6> home_icons{},home_labels{};
    std::array<Rect,4> panel_actions{}; // Back, Scan, Toggle, LaneVertex (Wi-Fi only)
    std::array<Rect,6> home{};
    std::array<Rect,ai_card_count> ai{};
    std::array<Rect,browser_site_count> browser_sites{};
    Rect browser_address, browser_open;
    std::array<Rect,4> power{}; // Quit, Restart, Cancel, Terminal
    std::vector<Rect> rows;
    std::vector<std::string> row_ids; // Parallel to visible panel rows, starting at first.
    std::vector<int> row_states;
    bool panel_enabled=false;
    std::string selected_id;
    int choice_links=0;
    bool selected_connected=false;
    int adapters=0;
    Hit focus_id;
    std::vector<Rect> choices; // the Wi-Fi card popup: Wi-Fi 1..n, Cancel
    int action_count=3;
    Rect back, close, preview, dialog;
    Rect panel_connect,panel_forget,edit_name,edit_secret,edit_connect,edit_cancel;
    Rect panel_feedback,edit_title,edit_error;
    bool editing=false,manual=false,forget_button=false;
    int columns=3, first=0;
    std::optional<Hit> hit(Page page, float x, float y) const;
};
struct LayoutOptions {
    float editor_height=0;
    bool manual_editor=true,forget_button=false,native_panel=false,cast=false;
    int action_count=3; // header buttons of a native panel: 2 Screencast, 4 Wi-Fi
    int choices=0;      // buttons of an open Wi-Fi card popup
};
Layout make_layout(float width, float height, int first, std::size_t games,const LayoutOptions& options={});
int visible_rows(float height);
int library_first(int selected, int first, std::size_t games, int rows=8);
struct ControllerIdentity { unsigned vendor=0,product=0; std::string name,path; };
bool built_in_controller(const ControllerIdentity&);
enum class Face { South, East, North, West };
std::optional<Input> face_action(Face face, unsigned vendor);
double controller_poll_interval(double now,double last_input,bool repeating);
enum class Source { Button, Axis, Touch, Keyboard, Mouse };
enum class FingerPhase { Down, Move, Up, Cancel };
struct Event {
    Source source=Source::Button;
    int device=0;
    Input action=Input::Accept;
    bool down=false;
    double time=0;
    int axis_x=0, axis_y=0;
    std::int64_t finger=0;
    float x=0, y=0;
    FingerPhase phase=FingerPhase::Down;
};
struct Dispatch { std::optional<Input> action; std::optional<Hit> hit; int scroll=0; };
class InputGate {
public:
    Dispatch handle(const Event&, const Layout&, Page);
    std::optional<Input> repeat(double now, Page page=Page::Home);
    void focus(bool active);
    // Seed held controls after draining evdev, without generating actions or repeats.
    bool sync_button(int device,int code,bool down);
    void seed_axis(int device,int x,int y);
    void finish_sync() { maybe_arm(); }
    void synchronize_neutral(bool neutral);
    std::optional<double> next_repeat() const;
private:
    using Key=std::pair<int,Input>;
    std::optional<Input> button(int device, Input action, bool down, double now, const Layout& layout);
    void maybe_arm();
    void cancel_accept();
    void synchronize_page(Page page);
    bool active_=true, awaiting_neutral_=false;
    std::map<Key,bool> held_;
    std::set<std::pair<int,int>> physical_buttons_;
    struct Press {
        Hit focus;
        std::string selected_id;
        bool connected;
        int links,adapters;
        std::size_t choices;
        bool enabled;
    };
    std::map<Key,Press> pending_;
    std::map<int,std::optional<Input>> axes_;
    std::optional<Key> repeating_;
    double repeat_at_=0;
    std::optional<std::int64_t> finger_;
    std::optional<Hit> touch_target_;
    std::size_t touch_choice_count_=0;
    int touch_choice_links_=0;
    bool touch_connected_=false,touch_enabled_=false;
    int touch_row_state_=0;
    std::optional<std::string> touch_item_id_;
    float touch_x_=0,touch_y_=0,touch_row_height_=1;
    int touch_rows_=0;
    bool touch_list_=false,touch_moved_=false,touch_scroll_=false;
    std::optional<Page> page_;
};
} // namespace claw
