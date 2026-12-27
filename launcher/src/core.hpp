#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace claw {
enum class Page { Home, Games, Power, Error, Wifi, Bluetooth, Cast, Lanes, Ai, Browser }; // Lanes: LaneVertex under Wi-Fi
enum class Input { Up, Down, Left, Right, Accept, Back, Home, Aux, Recent };
enum class Effect { None, Launch, PowerOff, Reboot, BrowserRecent };

inline constexpr int ai_card_count = 3;
inline constexpr int browser_site_count = 6;

struct Result {
    Effect effect = Effect::None;
    int index = -1;
};

struct Model {
    Page page = Page::Home;
    int home = 0;
    int game = 0;
    int ai = 0;
    int browser = 0;
    int power = 2;
    int columns = 3;
    std::size_t game_count = 0;
    Result input(Input input);
};

struct SteamCommand {
    bool direct = false;
    std::string id, bare_uri;
    std::size_t offset = 0, length = 0;
};
SteamCommand parse_steam_command(const std::string& command, bool steam_collection = false);

struct Game {
    std::string title, collection, file, command, workdir, artwork, steam_id;
};

// The curated catalog (*.games.txt) is the whole library; installed Steam apps
// appear only through catalog entries.
std::vector<Game> load_library(const std::filesystem::path& metadata);
} // namespace claw
