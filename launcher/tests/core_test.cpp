#include "core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
int checks = 0;
int failures = 0;

void check(bool condition, const char* expression, int line) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL line " << line << ": " << expression << '\n';
    }
}

#define CHECK(expression) check((expression), #expression, __LINE__)

struct Fixture {
    fs::path root;
    Fixture() {
        const auto temp = fs::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0;; ++i) {
            auto candidate = temp / ("claw-core-" + std::to_string(stamp) + "-" + std::to_string(i));
            std::error_code error;
            if (fs::create_directory(candidate, error)) {
                root.swap(candidate);
                break;
            }
            if (error && error != std::errc::file_exists)
                throw fs::filesystem_error("Could not create fixture", candidate, error);
        }
    }
    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;
    ~Fixture() {
        if (root.empty()) return;
        std::error_code error;
        fs::remove_all(root, error);
    }
    fs::path write(const fs::path& name, const std::string& contents) const {
        const auto path = root / name;
        fs::create_directories(path.parent_path());
        std::ofstream stream(path);
        stream << contents;
        if (!stream) throw std::runtime_error("Could not write fixture " + path.string());
        return path;
    }
};

const claw::Game* by_title(const std::vector<claw::Game>& games, const std::string& title) {
    const auto found = std::find_if(games.begin(), games.end(), [&](const auto& game) {
        return game.title == title;
    });
    return found == games.end() ? nullptr : &*found;
}

#ifndef _WIN32
std::string shell_output(const std::string& command) {
    FILE* pipe = popen(command.c_str(), "r");
    if (!pipe) throw std::runtime_error("Could not start shell fixture");
    std::string output;
    char buffer[1024];
    while (std::fgets(buffer, sizeof(buffer), pipe)) output += buffer;
    const int status = pclose(pipe);
    CHECK(status == 0);
    return output;
}
#endif

void navigation() {
    using namespace claw;
    Model model;
    CHECK(model.page == Page::Home);
    CHECK(model.home == 0);
    CHECK(model.game == 0);
    CHECK(model.power == 2);
    CHECK(model.columns == 3);
    CHECK(model.game_count == 0);
    CHECK(model.input(Input::Left).effect == Effect::None);
    CHECK(model.home == 0);
    model.input(Input::Up);
    CHECK(model.home == 0);

    for (int home = 0; home < 6; ++home) {
        model.home = home;
        model.input(Input::Left);
        CHECK(model.home == (home % 3 == 0 ? home : home - 1));
        model.home = home;
        model.input(Input::Right);
        CHECK(model.home == (home % 3 == 2 ? home : home + 1));
        model.home = home;
        model.input(Input::Up);
        CHECK(model.home == (home < 3 ? home : home - 3));
        model.home = home;
        model.input(Input::Down);
        CHECK(model.home == (home >= 3 ? home : home + 3));
    }
    model.home = 1;
    auto app = model.input(Input::Accept);
    CHECK(model.page == Page::Browser && app.effect == Effect::None);
    app = model.input(Input::Accept);
    CHECK(app.effect == Effect::Launch && app.index == 0);
    CHECK(model.input(Input::Back).effect == Effect::None && model.page == Page::Home);
    model.home = 2;
    CHECK(model.input(Input::Accept).effect == Effect::None && model.page != Page::Home);
    for (int card = 0; card < ai_card_count; ++card) {
        app = model.input(Input::Accept);
        CHECK(app.effect == Effect::Launch && app.index == card);
        model.input(Input::Right);
    }
    app = model.input(Input::Accept);
    CHECK(app.effect == Effect::Launch && app.index == ai_card_count - 1);
    model.input(Input::Left);
    app = model.input(Input::Accept);
    CHECK(app.effect == Effect::Launch && app.index == ai_card_count - 2);
    CHECK(model.input(Input::Back).effect == Effect::None && model.page == Page::Home && model.home == 2);
    for(int home=3;home<6;++home) {
        model.page=Page::Home; model.home=home;
        CHECK(model.input(Input::Accept).effect==Effect::None);
        CHECK(model.page==(home==3?Page::Wifi:(home==4?Page::Bluetooth:Page::Cast)));
        CHECK(model.input(Input::Back).effect==Effect::None);
        CHECK(model.page==Page::Home && model.home==home);
    }
    // LaneVertex sits under Wi-Fi: Back returns there, not Home
    model.page=Page::Lanes; model.home=3;
    CHECK(model.input(Input::Accept).effect==Effect::None && model.page==Page::Lanes);
    CHECK(model.input(Input::Back).effect==Effect::None && model.page==Page::Wifi);
    CHECK(model.input(Input::Back).effect==Effect::None && model.page==Page::Home && model.home==3);
    model.home = 0;
    CHECK(model.input(Input::Accept).effect == Effect::None);
    CHECK(model.page == Page::Games);
    CHECK(model.input(Input::Accept).effect == Effect::None);
    model.input(Input::Down);
    CHECK(model.game == 0);
    model.input(Input::Up);
    CHECK(model.game == 0);

    model.game_count = 3;
    model.input(Input::Down);
    model.input(Input::Down);
    model.input(Input::Down);
    CHECK(model.game == 2);
    model.input(Input::Right);
    CHECK(model.game == 2);
    const auto launch = model.input(Input::Accept);
    CHECK(launch.effect == Effect::Launch);
    CHECK(launch.index == 2);
    model.input(Input::Back);
    CHECK(model.page == Page::Home);
    CHECK(model.game == 2);
    model.input(Input::Accept);
    CHECK(model.page == Page::Games);
    CHECK(model.game == 2);
    model.input(Input::Up);
    CHECK(model.game == 1);
    model.input(Input::Up);
    model.input(Input::Up);
    CHECK(model.game == 0);

    model.game = 2;
    model.home = 4;
    model.input(Input::Home);
    CHECK(model.page == Page::Home);
    CHECK(model.home == 4);  // returns to the tile it left from
    CHECK(model.game == 2);
    model.home = 5;
    CHECK(model.input(Input::Back).effect == Effect::None);
    CHECK(model.page == Page::Power);
    CHECK(model.power == 2);
    model.input(Input::Right);
    model.input(Input::Down);
    CHECK(model.power == 3); // Terminal is the last choice
    const auto terminal = model.input(Input::Accept);
    CHECK(terminal.effect == Effect::Launch && terminal.index == 3);
    CHECK(model.page == Page::Home);
    CHECK(model.home == 5);
    model.input(Input::Back);
    model.input(Input::Left);
    CHECK(model.power == 1);
    CHECK(model.input(Input::Right).effect == Effect::None);
    CHECK(model.power == 2);
}

void power_safety() {
    using namespace claw;
    for(auto action:{Input::Accept,Input::Back}) {
        Model error; error.page=Page::Error; error.home=2;
        CHECK(error.input(action).effect==Effect::None);
        CHECK(error.page==Page::Home && error.home==2);
    }
    for (int choice = 0; choice < 3; ++choice) {
        Model model;
        model.home = 4;
        model.game = 8;
        model.input(Input::Back);
        for (int i = 2; i > choice; --i) {
            const auto result = model.input(Input::Left);
            CHECK(result.effect == Effect::None);
        }
        CHECK(model.power == choice);
        const auto result = model.input(Input::Accept);
        CHECK(result.effect == (choice == 0 ? Effect::PowerOff :
                                choice == 1 ? Effect::Reboot : Effect::None));
        CHECK(model.page == Page::Home);
        CHECK(model.home == 4);
        CHECK(model.game == 8);
    }
    Model model;
    model.input(Input::Back);
    model.input(Input::Up);
    model.input(Input::Up);
    model.input(Input::Up);
    CHECK(model.power == 0);
    CHECK(model.input(Input::Back).effect == Effect::None);
    CHECK(model.page == Page::Home);
    model.input(Input::Back);
    CHECK(model.power == 2);
    model.input(Input::Left);
    model.home = 1;  // Browser
    CHECK(model.input(Input::Home).effect == Effect::None);
    CHECK(model.page == Page::Home);
    CHECK(model.home == 1);
    CHECK(model.input(Input::Accept).effect == Effect::None);  // Opening Browser shows its menu first.
    CHECK(model.page == Page::Browser);
    CHECK(model.browser == 0);
    model.input(Input::Right);
    CHECK(model.browser == 1);
    const auto recent = model.input(Input::Recent);
    CHECK(recent.effect == Effect::BrowserRecent && recent.index == 1);
    model.input(Input::Up);
    CHECK(model.input(Input::Accept).index == -1);
    model.input(Input::Back);
    model.page = Page::Error;
    model.game = 7;
    model.input(Input::Home);
    CHECK(model.page == Page::Home);
    CHECK(model.game == 7);
    model.page = Page::Games;
    model.game_count = 1;
    const auto result = model.input(Input::Accept);
    CHECK(result.effect == Effect::Launch);
    CHECK(result.index == 0);
    CHECK(model.game == 0);
    model.page = Page::Home;
    model.columns = 2;
    model.home = 1;
    model.input(Input::Down);
    CHECK(model.home == 3);
    model.input(Input::Down);
    CHECK(model.home == 5);
    model.input(Input::Down);
    CHECK(model.home == 5);
    model.input(Input::Up);
    CHECK(model.home == 3);
    model.columns = 0;
    model.input(Input::Right);
    CHECK(model.home == 3);
}

void metadata() {
    using namespace claw;
    Fixture fixture;
    const std::string filename = "O'Brien $HOME `printf BAD` $(printf BAD) Story.rom";
    const auto path = fixture.write("library/.games.txt",
        "# Metadata defaults and game overrides\n"
        "collection: system\nlaunch: forbidden\ngame: Excluded collection\n"
        "collection: Settings\nshortname: SyStEm\nlaunch: forbidden\n"
        "game: Excluded shortname\n"
        "collection: Emulators\nshortname: emulators\nlaunch: printf '%s' {file.path}\n"
        "game: Alpha\nfile: roms/" + filename + "\nassets.boxFront: covers/Alpha art.png\n"
        "game: Bravo override\nfile: roms/unused.rom\nlaunch: custom-wrapper --fast\n"
        "workdir: /tmp/custom-workdir\n"
        "game: Charlie default again\nfile: roms/next.rom\n"
        "game: Missing file\n"
        "game: Missing command\nlaunch: \n"
        "game: \nlaunch: valid-wrapper\n"
        "collection: Quoted\nlaunch: printf '%s' \"{file.path}\"\n"
        "game: Delta double quoted\nfile: roms/" + filename + "\n"
        "game: Echo names\nfile: roms/" + filename + "\n"
        "launch: printf '%s|%s' {file.name} {file.basename}\n"
        "game: Foxtrot single quoted\nfile: roms/" + filename + "\n"
        "launch: printf '%s' '{file.path}'\n"
        "collection: No default\n"
        "game: No inherited command\nfile: unused.rom\n"
        "game: Golf static command\nlaunch: explicit-wrapper\n");
    const auto games = load_library(path);
    CHECK(games.size() == 7);
    CHECK(by_title(games, "Excluded collection") == nullptr);
    CHECK(by_title(games, "Excluded shortname") == nullptr);
    CHECK(by_title(games, "Missing file") == nullptr);
    CHECK(by_title(games, "Missing command") == nullptr);
    CHECK(by_title(games, "No inherited command") == nullptr);
    const auto alpha = by_title(games, "Alpha");
    CHECK(alpha != nullptr);
    if (alpha) {
        CHECK(alpha->collection == "Emulators");
        CHECK(alpha->file == (path.parent_path() / "roms" / filename).string());
        CHECK(alpha->workdir == "/home/claw");
        CHECK(alpha->artwork == (path.parent_path() / "covers/Alpha art.png").string());
    }
    const auto bravo = by_title(games, "Bravo override");
    CHECK(bravo != nullptr);
    if (bravo) {
        CHECK(bravo->command == "custom-wrapper --fast");
        CHECK(bravo->workdir == "/tmp/custom-workdir");
    }
    const auto charlie = by_title(games, "Charlie default again");
    CHECK(charlie != nullptr);
    if (charlie) {
        CHECK(charlie->workdir == "/home/claw");
    }
    const auto delta = by_title(games, "Delta double quoted");
    CHECK(delta != nullptr);
    const auto echo = by_title(games, "Echo names");
    CHECK(echo != nullptr);
    const auto foxtrot = by_title(games, "Foxtrot single quoted");
    CHECK(foxtrot != nullptr);
#ifndef _WIN32
    if (alpha) CHECK(shell_output(alpha->command) == alpha->file);
    if (charlie) CHECK(shell_output(charlie->command) == charlie->file);
    if (delta) CHECK(shell_output(delta->command) == delta->file);
    if (echo) CHECK(shell_output(echo->command) == filename + "|" + fs::path(filename).stem().string());
    if (foxtrot) CHECK(shell_output(foxtrot->command) == foxtrot->file);
#endif
    CHECK(load_library(fixture.root / "absent").empty());
}

void catalog_only_library() {
    using namespace claw;
    Fixture fixture;
    fixture.write("library/.games.txt",
        "collection: Steam\n"
        "game: Custom Hundred\nlaunch: special-wrapper steam://rungameid/100 --profile mine\n"
        "game: Zebra custom\nlaunch: SteamAppId=101 special-wrapper steam:101\n");
    fixture.write("library/nested/.games.txt",
        "collection: Duplicate\ngame: Duplicate Hundred\nlaunch: steam:100\n");
    // An installed Steam app without a catalog entry stays out of the library.
    fixture.write("Steam/steamapps/appmanifest_102.acf",
        "\"AppState\"\n{\n\"appid\" \"102\"\n\"name\" \"Delta\"\n\"StateFlags\" \"4\"\n}\n");
    const auto games = load_library(fixture.root / "library");
    std::vector<std::string> titles;
    for (const auto& game : games) titles.push_back(game.title);
    CHECK((titles == std::vector<std::string>{"Custom Hundred", "Zebra custom"}));
    const auto custom = by_title(games, "Custom Hundred");
    CHECK(custom != nullptr);
    if (custom) CHECK(custom->steam_id == "100");
    const auto zebra = by_title(games, "Zebra custom");
    CHECK(zebra != nullptr);
    if (zebra) CHECK(zebra->steam_id == "101");
    CHECK(by_title(games, "Duplicate Hundred") == nullptr);
    CHECK(by_title(games, "Delta") == nullptr);
}

void live_metadata_spellings() {
    using namespace claw;
    Fixture fixture;
    const auto path = fixture.write("games/pc.games.txt",
        "collection: PC\n"
        "game: Custom wrapper\nfile: steam:200\nlaunch: existing-lutris-wrapper custom-game\n"
        "assets.box_front: assets/custom-game.avif\n");
    const auto games = load_library(path.parent_path());
    CHECK(games.size() == 1);
    const auto custom = by_title(games, "Custom wrapper");
    CHECK(custom != nullptr);
    if (custom) {
        CHECK(custom->steam_id == "200");
        CHECK(custom->command == "existing-lutris-wrapper custom-game");
        CHECK(custom->artwork == (path.parent_path() / "assets/custom-game.avif").string());
    }
}



}

int main() {
    try {
        navigation();
        power_safety();
        metadata();
        catalog_only_library();
        live_metadata_spellings();
    } catch (const std::exception& error) {
        ++failures;
        std::cerr << "FAIL exception: " << error.what() << '\n';
    }
    std::cout << (failures == 0 ? "PASS" : "FAIL") << ": " << checks << " checks, "
              << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
