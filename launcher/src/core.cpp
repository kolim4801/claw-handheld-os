#include "core.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <limits>
#include <set>
#include <string_view>

namespace fs = std::filesystem;

namespace {
std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

std::string lower(std::string value) {
    for (char& character : value) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

bool number(const std::string& value, std::uint64_t& result) {
    if (value.empty()) return false;
    result = 0;
    for (char raw : value) {
        const auto character = static_cast<unsigned char>(raw);
        unsigned digit;
        if (character >= '0' && character <= '9') digit = character - '0';
        else return false;
        if (result > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        result = result * 10 + digit;
    }
    return true;
}

std::string shell_single_quote(const std::string& value) {
    std::string result = "'";
    for (char c : value) {
        if (c == '\'') result += "'\\''";
        else result += c;
    }
    return result + "'";
}

bool skip_substitution(const std::string& command, std::size_t& pos) {
    enum class Phase { Subject, AwaitIn, PatternStart, PatternRest, Body };
    struct Frame {
        char close, quote;
        std::vector<Phase> cases{};
        bool in_word=false, command_start=true;
    };
    const auto opener = [&]() -> Frame {
        if (command[pos++] == '`') return {'`', '`'};
        return {command[pos++] == '{' ? '}' : ')', 0};
    };
    std::vector<Frame> stack{opener()};
    while (!stack.empty()) {
        if (pos == command.size()) return false;
        const char ch = command[pos++];
        const char q = stack.back().quote;
        if (!q && stack.back().close == ')') {
            auto& frame = stack.back();
            if (ch == '#' && !frame.in_word) return false;
            auto& cases = frame.cases;
            const auto phase = [&](Phase p) { return !cases.empty() && cases.back() == p; };
            const bool pattern = phase(Phase::PatternStart) || phase(Phase::PatternRest);
            constexpr std::string_view separators = " \t;|&()<>";
            if (separators.find(ch) == separators.npos) {
                if (!frame.in_word) {
                    const auto start = pos - 1;
                    const auto word = std::string_view(command).substr(start, command.find_first_of(separators, start) - start);
                    frame.in_word = true;
                    if (phase(Phase::Subject)) cases.back() = Phase::AwaitIn;
                    else if (phase(Phase::AwaitIn) && word == "in") cases.back() = Phase::PatternStart;
                    else if (word == "esac" && (phase(Phase::PatternStart) || (phase(Phase::Body) && frame.command_start)))
                        cases.pop_back();
                    else if (pattern) cases.back() = Phase::PatternRest;
                    else if (frame.command_start && word == "case")
                        cases.push_back(Phase::Subject);
                    frame.command_start = frame.command_start && (word == "then" || word == "do" || word == "else" ||
                        word == "elif" || word == "if" || word == "while" || word == "until" || word == "!" || word == "{");
                }
            } else {
                frame.in_word = false;
                if (pattern && (ch == '(' || ch == '|')) { cases.back() = Phase::PatternRest; continue; }
                if (pattern && ch == ')') {
                    cases.back() = Phase::Body;
                    frame.command_start = true;
                    continue;
                }
                if (phase(Phase::Body) && ch == ';' && (command[pos] == ';' || command[pos] == '&')) {
                    if (command[pos++] == ';' && command[pos] == '&') ++pos;
                    cases.back() = Phase::PatternStart;
                }
                if (ch == ';' || ch == '&' || ch == '|' || ch == '(' || ch == ')') frame.command_start = true;
            }
        }
        if (ch == '\\' && q != '\'' && pos < command.size()) ++pos;
        else if (q == '`') { if (ch == '`') stack.pop_back(); }
        else if (q && ch == q) stack.back().quote = 0;
        else if (q != '\'' && (ch == '`' || (ch == '$' && (command[pos] == '(' || command[pos] == '{')))) {
            --pos;
            stack.push_back(opener());
        }
        else if (!q && (ch == '\'' || ch == '"')) stack.back().quote = ch;
        else if (!q && ch == '(' && stack.back().close == ')') stack.push_back({')', 0});
        else if (!q && ch == stack.back().close) stack.pop_back();
    }
    return true;
}

// Like .desktop files, local user-owned .games.txt files define trusted commands.
// Quote filenames as single arguments for the outer /bin/sh -c. The catalog
// author controls how the launched program interprets those arguments.
bool substitute_file(std::string& command, const std::string& file) {
    // Catalog launch fields are single-line entries (read with std::getline).
    if (command.find_first_of("\0\r\n", 0, 3) != command.npos) return false;
    const auto has_placeholder = [](std::string_view text) {
        return text.find("{file.path}") != text.npos || text.find("{file.name}") != text.npos ||
               text.find("{file.basename}") != text.npos;
    };
    if (!has_placeholder(command)) return true;
    // Comment-only references must not opt a static launch into template validation.
    bool word_start = true;
    char quoted = 0;
    for (std::size_t i = 0; i < command.size(); ++i) {
        const char c = command[i];
        if (quoted != '\'' && (c == '`' || (c == '$' && (command[i + 1] == '(' || command[i + 1] == '{')))) {
            if (!skip_substitution(command, i)) return false;
            --i;
        } else if (!quoted && word_start && c == '#') {
            if (!has_placeholder(std::string_view(command).substr(0, i))) return true;
            break;
        } else if (c == '\\' && quoted != '\'') ++i;
        else if (c == quoted) quoted = 0;
        else if (!quoted && (c == '\'' || c == '"')) quoted = c;
        word_start = !quoted && std::string_view(" \t;|&()").find(c) != std::string_view::npos;
    }
    if (file.find_first_of("\0\r\n", 0, 3) != file.npos) return false;

    bool executable = false;
    constexpr std::string_view names = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    std::string result;
    std::size_t copied = 0;
    for (std::size_t pos = 0; (pos = command.find_first_not_of(" \t", pos)) != std::string::npos;) {
        // The final append preserves the trailing comment verbatim.
        if (command[pos] == '#') break;
        if (executable && (command[pos] == ';' || command[pos] == '&')) {
            const auto tail = command.find_first_not_of(" \t", pos + 1);
            if (tail == command.npos || command[tail] == '#') break;
            return false;
        }
        const auto op = command.find_first_not_of("0123456789", pos);
        const bool redirect = op != command.npos && (command[op] == '<' || command[op] == '>');
        if (redirect) {
            if (command.compare(op, 2, "<<") == 0) return false;
            pos = op + 1;
            if (command[pos] == '&' || command.compare(op, 2, "<>") == 0 || command.compare(op, 2, ">>") == 0 || command.compare(op, 2, ">|") == 0) ++pos;
            pos = command.find_first_not_of(" \t", pos);
            if (pos == command.npos || command[pos] == '#') return false;
        }
        const auto start = pos;
        char quote = 0;
        bool has_expansion = false;
        while (pos < command.size()) {
            const char c = command[pos];
            if (!quote && (c == ' ' || c == '\t' || c == '<' || c == '>' || c == ';' || c == '&')) break;
            if (!quote && std::string_view("|()").find(c) != std::string_view::npos) return false;
            const char next = command[++pos];
            if (quote != '\'' && c == '$') has_expansion = true;
            if (quote != '\'' && (c == '`' || (c == '$' && (next == '(' || next == '[')))) return false;
            if (quote != '\'' && c == '$' && next == '{') {
                const auto end = command.find_first_not_of(names, pos + 1);
                if (end == command.npos || end == pos + 1 || command[end] != '}') return false;
            }
            if (!quote && c == '$' && (next == '\'' || next == '"')) return false;
            if (c == '\\' && quote != '\'') {
                if (!next) return false;
                ++pos;
            } else if (c == quote) quote = 0;
            else if (!quote && (c == '\'' || c == '"')) quote = c;
        }
        if (quote || pos == start) return false;
        std::string_view word(command.data() + start, pos - start);
        if (!has_placeholder(word)) {
            if (!redirect && !executable) {
                const auto eq = word.find('=');
                if (eq != word.npos && eq > 0 && !std::isdigit(static_cast<unsigned char>(word.front())) &&
                    word.find_first_not_of(names) == eq) continue;
                if (word == "!") continue;
                if (has_expansion) return false;
                executable = true;
            }
            continue;
        }
        if (!executable || file.empty()) return false;
        if ((word.front() == '\'' || word.front() == '"') && word.back() == word.front())
            word = word.substr(1, word.size() - 2);
        result.append(command, copied, start - copied);
        if (word == "{file.path}") result += shell_single_quote(file);
        else if (word == "{file.name}") result += shell_single_quote(fs::path(file).filename().string());
        else if (word == "{file.basename}") result += shell_single_quote(fs::path(file).stem().string());
        else return false;
        copied = pos;
    }
    result.append(command, copied);
    command.swap(result);
    return true;
}

std::string app_number(const std::string& digits) {
    std::uint64_t id = 0;
    return number(digits, id) && id != 0 ? std::to_string(id) : std::string{};
}

std::string steam_uri(const std::string& value) {
    for (std::string_view prefix : {"steam://rungameid/", "steam://run/", "steam://launch/"})
        if (value.rfind(prefix, 0) == 0) return app_number(value.substr(prefix.size(), value.find('/', prefix.size()) - prefix.size()));
    if (value.rfind("steam:", 0) == 0) return app_number(value.substr(6));
    return {};
}

struct CommandWord {
    std::string value;
    std::size_t start, end;
    bool can_assign, literal;
};

std::vector<CommandWord> simple_command(const std::string& command) {
    // Catalog launch fields are single-line entries (read with std::getline).
    if (command.find_first_of("\0\r\n", 0, 3) != command.npos) return {};
    std::vector<CommandWord> args;
    std::size_t pos = 0, offset = 0;
    auto more_source = [&] {
        while (pos < command.size() && (command[pos] == ' ' || command[pos] == '\t')) ++pos;
        return pos < command.size() && std::string_view("#;|&").find(command[pos]) == std::string_view::npos;
    };
    auto read_word = [&](CommandWord& token) {
        if (!more_source()) return false;
        offset = pos;
        auto& word = token.value;
        token.literal = true;
        bool name = true;
        char quote = 0;
        while (pos < command.size()) {
            char c = command[pos];
            if (!quote && std::string_view(" \t;|&<>()").find(c) != std::string_view::npos) break;
            if (!quote && (c == '*' || c == '?' || c == '[')) token.literal = false;
            ++pos;
            if (name) {
                if (c == '=') token.can_assign = !word.empty();
                name = c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                       (!word.empty() && c >= '0' && c <= '9');
            }
            if (quote != '\'' && (c == '`' || (c == '$' && (command[pos] == '(' || command[pos] == '{')))) {
                token.literal = false;
                const auto start = --pos;
                if (!skip_substitution(command, pos)) return false;
                word.append(command, start, pos - start);
                continue;
            }
            if (quote != '\'' && c == '$' && (std::isalnum(static_cast<unsigned char>(command[pos])) ||
                std::string_view("_@*#?$!-").find(command[pos]) != std::string_view::npos))
                token.literal = false;
            if (quote && c == quote) { quote = 0; continue; }
            if (!quote && (c == '\'' || c == '"')) { quote = c; continue; }
            if (c == '\\' && quote != '\'') {
                if (pos == command.size()) return false;
                if (quote && std::string_view("\\\"$`").find(command[pos]) == std::string_view::npos)
                    word += '\\';
                c = command[pos++];
            }
            word += c;
        }
        return !quote && pos != offset;
    };
    while (more_source()) {
        const auto op = command.find_first_not_of("0123456789", pos);
        CommandWord token{};
        if (op != command.npos && (command[op] == '<' || command[op] == '>')) {
            if (command.compare(op, 2, "<<") == 0) return {};
            pos = op + 1;
            if (command[pos] == '&' || command.compare(op, 2, "<>") == 0 || command.compare(op, 2, ">>") == 0 || command.compare(op, 2, ">|") == 0) ++pos;
            if (!read_word(token)) return {};
        } else {
            if (!read_word(token)) return {};
            args.push_back({std::move(token.value), offset, pos, token.can_assign, token.literal});
        }
    }
    if (pos < command.size() && (command[pos] == ';' || command[pos] == '&')) ++pos;
    pos = command.find_first_not_of(" \t", pos);
    if (pos != command.npos && command[pos] != '#') return {};
    return args;
}
} // namespace

// Recognize direct Steam launches, bare URIs and SteamAppId= prefixes. Steam catalogs can identify wrappers by URI.
claw::SteamCommand claw::parse_steam_command(const std::string& command, bool steam_collection) {
    const auto args = simple_command(command);
    std::size_t i = 0;
    while (i < args.size() && command.compare(args[i].start, args[i].end - args[i].start, "!") == 0) ++i;
    std::string declared;
    while (i < args.size() && args[i].can_assign) {
        const auto& assignment = args[i++].value;
        if (assignment.rfind("SteamAppId=", 0) == 0) declared = app_number(assignment.substr(11));
    }
    if (i == args.size()) return {};
    const auto& executable = args[i++];
    if (executable.literal && executable.value.rfind("steam:", 0) == 0) {
        const auto id = steam_uri(executable.value);
        if (id.empty() || i != args.size()) return {};
        const auto uri = executable.value.rfind("steam://", 0) == 0 ? executable.value : "steam://rungameid/" + id;
        return {true, id, uri, executable.start, executable.end - executable.start};
    }

    const bool direct = executable.literal && fs::path(executable.value).filename() == "steam";
    if (!direct && !steam_collection && declared.empty()) return {};
    for (; i < args.size(); ++i) {
        if (!args[i].literal) continue;
        const auto& arg = args[i].value;
        if (direct && arg == "-applaunch") {
            if (i + 1 == args.size()) return {};
            const auto& operand = args[i + 1];
            return {true, operand.literal ? app_number(operand.value) : std::string{}, {}, 0};
        }
        const auto id = steam_uri(arg);
        if (!id.empty()) return {direct, id, {}, 0};
    }
    return {direct, declared, {}, 0};
}

namespace {

std::string resolve(const fs::path& directory, const std::string& value, bool preserve_leaf = false) {
    if (value.empty()) return value;
    const fs::path path(value);
    const auto combined = path.is_absolute() ? path : directory / path;
    std::error_code error;
    const bool keep = preserve_leaf && path.has_filename() && path.filename() != "." && path.filename() != "..";
    const auto base = keep ? combined.parent_path() : combined;
    auto resolved = fs::weakly_canonical(base, error);
    if (error) resolved = base.lexically_normal();
    if (keep) resolved /= path.filename();
    return resolved.string();
}

void read_metadata(const fs::path& path, std::vector<claw::Game>& games) {
    std::ifstream stream(path);
    if (!stream) return;
    const auto directory = fs::absolute(path).parent_path();
    std::string collection, shortname, launch, workdir = "/home/claw";
    claw::Game game;
    bool active = false;
    const auto flush = [&] {
        if (!active || game.title.empty() || trim(game.command).empty() ||
            lower(collection) == "system" || lower(shortname) == "system") return;
        if (game.file.rfind("steam://", 0) != 0 && steam_uri(game.file).empty()) game.file = resolve(directory, game.file, true);
        if (!substitute_file(game.command, game.file)) return;
        game.steam_id = claw::parse_steam_command(game.command, lower(collection) == "steam").id;
        if (game.steam_id.empty()) game.steam_id = steam_uri(game.file);
        games.push_back(game);
    };
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        line.erase(0, line.find_first_not_of(" \t"));
        if (line.empty() || line.front() == '#') continue;
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        const auto key = lower(trim(line.substr(0, colon)));
        auto value = line.substr(colon + 1);
        if (key == "launch") {
            value.erase(0, value.find_first_not_of(" \t"));
            const auto end = value.find_last_not_of(" \t") + 1;
            auto start = end;
            while (start && value[start - 1] == '\\') --start;
            if (end < value.size()) value.resize(end + (end - start) % 2);
        } else value = trim(value);
        if (key == "collection") {
            flush();
            active = false;
            collection = value;
            shortname.clear();
            launch.clear();
            workdir = "/home/claw";
        } else if (key == "shortname") {
            shortname = value;
        } else if (key == "game") {
            flush();
            game = {};
            game.title = value;
            game.collection = collection;
            game.command = launch;
            game.workdir = workdir;
            active = true;
        } else if (key == "launch") {
            if (active) game.command = value;
            else launch = value;
        } else if (key == "workdir" || key == "workingdir" || key == "workingdirectory" || key == "cwd") {
            const auto resolved = value.empty() ? "/home/claw" : resolve(directory, value);
            if (active) game.workdir = resolved;
            else workdir = resolved;
        } else if (active && (key == "file" || key == "files") && game.file.empty()) {
            game.file = value;
        } else if (active && (key == "assets.boxfront" || key == "assets.box_front" || key == "assets.poster" || key == "assets.screenshot")) {
            if (!value.empty() && (game.artwork.empty() || key == "assets.boxfront" || key == "assets.box_front"))
                game.artwork = resolve(directory, value, true);
        }
    }
    flush();
}

} // namespace

namespace claw {
Result Model::input(Input input) {
    if (input == Input::Home) {
        // Keep the tile: leaving Browser, Terminal, Wi-Fi or the library lands on the
        // tile it was opened from.
        page = Page::Home;
        home = std::clamp(home, 0, 5);
        return {};
    }
    if (page == Page::Home) {
        home = std::clamp(home, 0, 5);
        const int width = std::clamp(columns, 1, 6);
        if (input == Input::Left && home % width != 0) --home;
        else if (input == Input::Right && home % width != width - 1 && home < 5) ++home;
        else if (input == Input::Up && home >= width) home -= width;
        else if (input == Input::Down && home + width < 6) home += width;
        else if (input == Input::Back) { page = Page::Power; power = 2; }
        else if (input == Input::Accept) {
            if (home == 0) page = Page::Games;
            else if (home == 1) { page = Page::Browser; browser = 0; }
            else if (home == 2) { page = Page::Ai; ai = 0; }
            else if(home>=3) page=home==3?Page::Wifi:(home==4?Page::Bluetooth:Page::Cast);
        }
    } else if (page == Page::Browser) {
        const int width = std::clamp(columns, 2, 3);
        if (input == Input::Back) page = Page::Home;
        else if (input == Input::Recent) return {Effect::BrowserRecent, browser};
        else if (input == Input::Aux) return {Effect::Launch, -1};
        else if (input == Input::Accept) return {Effect::Launch, browser};
        else if (input == Input::Up && browser >= 0) browser = browser >= width ? browser - width : -1;
        else if (input == Input::Down && browser + width < browser_site_count)
            browser = browser < 0 ? 0 : browser + width;
        else if (input == Input::Left && browser > 0 && browser % width != 0) --browser;
        else if (input == Input::Right && browser >= 0 && browser + 1 < browser_site_count &&
                 browser % width != width - 1) ++browser;
    } else if (page == Page::Ai) {
        if (input == Input::Back) page = Page::Home;
        else if (input == Input::Left) ai = std::max(0, ai - 1);
        else if (input == Input::Right) ai = std::min(ai_card_count - 1, ai + 1);
        else if (input == Input::Accept) return {Effect::Launch, ai};
    } else if (page == Page::Games) {
        const auto count = std::min<std::size_t>(game_count, std::numeric_limits<int>::max());
        game = count == 0 ? 0 : std::clamp(game, 0, static_cast<int>(count) - 1);
        if (input == Input::Back) page = Page::Home;
        else if (input == Input::Up && game > 0) --game;
        else if (input == Input::Down && static_cast<std::size_t>(game + 1) < count) ++game;
        else if (input == Input::Accept && count > 0) return {Effect::Launch, game};
    } else if(page==Page::Lanes) {
        if(input==Input::Back) page=Page::Wifi;
    } else if(page==Page::Wifi || page==Page::Bluetooth || page==Page::Cast || page==Page::Error) {
        if(input==Input::Back || (page==Page::Error && input==Input::Accept)) page=Page::Home;
    } else if (page == Page::Power) { // Quit, Restart, Cancel, Terminal
        power = std::clamp(power, 0, 3);
        if (input == Input::Left || input == Input::Up) power = std::max(0, power - 1);
        else if (input == Input::Right || input == Input::Down) power = std::min(3, power + 1);
        else if (input == Input::Back) page = Page::Home;
        else if (input == Input::Accept) {
            page = Page::Home;
            if (power == 0) return {Effect::PowerOff, 0};
            if (power == 1) return {Effect::Reboot, 1};
            if (power == 3) return {Effect::Launch, 3};
        }
    }
    return {};
}

std::vector<Game> load_library(const fs::path& metadata) {
    std::vector<Game> games;
    std::vector<fs::path> files;
    std::error_code error;
    const auto catalog = [](const fs::path& path) {
        constexpr std::string_view suffix = ".games.txt";
        const auto name = path.filename().string();
        return name.size() >= suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (fs::is_regular_file(metadata, error) && catalog(metadata)) files.push_back(metadata);
    else if (fs::is_directory(metadata, error)) {
        // Keep sibling directories pending even if reading one directory fails.
        std::vector<fs::path> pending{metadata};
        while (!pending.empty()) {
            const auto directory = std::move(pending.back());
            pending.pop_back();
            fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, error), end;
            if (error) continue;
            for (; it != end; it.increment(error)) {
                if (error) break;
                std::error_code entry_error;
                const auto status = it->symlink_status(entry_error);
                if (entry_error) continue;
                if (fs::is_directory(status)) {
                    pending.push_back(it->path());
                    continue;
                }
                if (!catalog(it->path())) continue;
                // Follow file links only. Directory links could form cycles.
                if (it->is_regular_file(entry_error) && !entry_error) files.push_back(it->path());
            }
        }
    }
    std::sort(files.begin(), files.end());
    for (const auto& path : files) read_metadata(path, games);
    std::set<std::string> ids;
    games.erase(std::remove_if(games.begin(), games.end(), [&](const auto& game) {
        return !game.steam_id.empty() && !ids.insert(game.steam_id).second;
    }), games.end());
    std::stable_sort(games.begin(), games.end(), [](const auto& left, const auto& right) {
        return lower(left.title) < lower(right.title);
    });
    return games;
}

} // namespace claw
