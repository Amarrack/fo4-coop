#include "menu_join.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <vector>

#include <imgui.h>

#include "coop_service.h"
#include "diag.h"
#include "frame_pace.h"
#include "intro_skip.h"
#include "overlay.h"
#include "settings.h"
#include "steam_net.h"
#include "ui_theme.h"
#include "wp/messages.h"
#include "wp/save_name.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#undef ERROR

namespace wp::plugin::menu_join {
namespace {

using Clock = std::chrono::steady_clock;

std::atomic<bool> g_enabled = true;

// ---- What the player chose, kept until the game is loaded (any thread) ----
struct Pending {
    std::uint64_t     lobby = 0;
    std::string       host;
    std::string       character;      // shown while waiting; empty for a new one
    bool              newCharacter = false;
    Clock::time_point chosenAt{};
    bool              started = false;       // F4SE said the new game or the load is there
    Clock::time_point readySince{};          // when the game first looked ready (0 = not yet)
};
std::mutex             g_mtx;
std::optional<Pending> g_pending;  // guarded by g_mtx

constexpr auto kGiveUp = std::chrono::minutes(30);       // a choice nobody followed up
constexpr auto kManualHint = std::chrono::seconds(8);    // still on the main menu: say how to go on by hand
constexpr auto kSettle = std::chrono::seconds(3);        // in game this long before joining

// ---- The screen (render thread only) ----
bool g_classic = false;          // the player asked for the Co-op window instead
std::vector<steam::HostingFriend> g_friends;
Clock::time_point g_friendsAt{};
Clock::time_point g_openedAt{};
std::uint64_t g_pickedLobby = 0;
std::vector<SavedCharacter> g_characters;
std::string g_savesNote;         // why the list is empty, if it is
int  g_pickedCharacter = -2;     // -2 nothing, -1 new character, else an index
bool g_wantsCursor = false;
bool g_wasAtMenu = false;

bool menuOpen(const char* name) {
    auto* ui = RE::UI::GetSingleton();
    return ui && ui->GetMenuOpen(RE::BSFixedString(name));
}

bool atMainMenu() { return menuOpen("MainMenu") && !menuOpen("LoadingMenu"); }

std::filesystem::path savesFolder() {
    PWSTR p = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p)) && p) out = p;
    if (p) CoTaskMemFree(p);
    if (out.empty()) return out;
    return out / "My Games" / std::string(F4SE::GetSaveFolderName()) / "Saves";
}

void scanCharacters() {
    g_characters.clear();
    g_savesNote.clear();
    const auto folder = savesFolder();
    std::error_code ec;
    std::vector<SaveName> saves;
    std::size_t files = 0;
    if (!folder.empty())
        for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            const auto ext = path.extension().string();
            if (ext != ".fos" && ext != ".FOS") continue;
            ++files;
            // File names are ASCII by the game's own rule (the name is in hex).
            try {
                if (auto s = parseSaveName(path.filename().string())) saves.push_back(std::move(*s));
            } catch (...) {  // a name Windows can't give as plain text: not one of the game's
            }
        }
    g_characters = groupCharacters(saves);
    if (g_characters.empty())
        g_savesNote = files ? "No save here could be read by name." : "No saved games found.";
    LOG_I(Ui, "join screen: {} characters in {} saves ({} files) in {}", g_characters.size(), saves.size(), files,
          folder.string());
}

// "20261220094848" (UTC) as a local date, "2026-12-20".
std::string localDate(const std::string& stamp) {
    if (stamp.size() != 14) return {};
    SYSTEMTIME utc{}, local{};
    utc.wYear = static_cast<WORD>(std::stoi(stamp.substr(0, 4)));
    utc.wMonth = static_cast<WORD>(std::stoi(stamp.substr(4, 2)));
    utc.wDay = static_cast<WORD>(std::stoi(stamp.substr(6, 2)));
    utc.wHour = static_cast<WORD>(std::stoi(stamp.substr(8, 2)));
    utc.wMinute = static_cast<WORD>(std::stoi(stamp.substr(10, 2)));
    if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local)) local = utc;
    return std::format("{:04}-{:02}-{:02}", local.wYear, local.wMonth, local.wDay);
}

std::string playedText(std::uint32_t minutes) {
    if (minutes < 60) return std::format("{} min played", minutes);
    return std::format("{} h {} min played", minutes / 60, minutes % 60);
}

// Why this friend's game can't be joined; empty when it can.
std::string cantJoin(const steam::HostingFriend& f) {
    const int ours = static_cast<int>(kProtocolVersion);
    if (f.protocol && f.protocol > ours)
        return "their WastelandParty is newer than yours: update with the launcher";
    if (f.protocol && f.protocol < ours) return "their WastelandParty is older than yours: they need to update";
    if (f.maxPlayers > 0 && f.players >= f.maxPlayers) return "full";
    return {};
}

void warn(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.3f, 1.f));
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}

// Loads the save or starts the new game, and remembers whom to join afterwards.
void go(const steam::HostingFriend& host, int character) {
    Pending p;
    p.lobby = host.lobby;
    p.host = host.name.empty() ? "your friend" : host.name;
    p.newCharacter = character < 0;
    p.chosenAt = Clock::now();
    std::string save;
    if (!p.newCharacter) {
        const auto& c = g_characters[static_cast<std::size_t>(character)];
        p.character = c.name.empty() ? "your character" : c.name;
        save = c.newestFile;
    }
    {
        std::scoped_lock l(g_mtx);
        g_pending = p;
    }
    LOG_I(Ui, "join screen: joining {} (lobby {}) with {}", p.host, p.lobby,
          p.newCharacter ? std::string("a new character") : std::format("'{}', save {}", p.character, save));
    if (p.newCharacter) {
        // The main menu starts a new game itself when this is set: the same flag its own NEW sets.
        Scaleform::Ptr<RE::MainMenu> menu;
        if (auto* ui = RE::UI::GetSingleton()) menu = ui->GetMenu<RE::MainMenu>();
        if (menu) {
            menu->queueStartNewGame = true;
            LOG_I(Ui, "join screen: asked the main menu for a new game");
        } else {
            LOG_W(Ui, "join screen: no main menu to ask for a new game");
        }
    } else {
        // The console's own "load": the main menu takes it like a pick from its LOAD list.
        intro_skip::runConsole(std::format("load \"{}\"", save));
    }
    overlay::setOpen(false);
}

void cancel(const char* why) {
    std::scoped_lock l(g_mtx);
    if (g_pending) LOG_I(Ui, "join screen: no longer joining {} ({})", g_pending->host, why);
    g_pending.reset();
}

// The words under the entry and on the banner while a choice waits for its game.
std::string pendingLine(const Pending& p, bool onMenu) {
    const auto waited = Clock::now() - p.chosenAt;
    if (onMenu && waited > kManualHint)
        return p.newCharacter
                   ? std::format("The new game did not start by itself. Choose NEW here: you will join {} as soon as your "
                                 "character stands in Sanctuary.", p.host)
                   : std::format("{} did not load by itself. Choose LOAD here and pick a save: you will join {} as soon "
                                 "as it is loaded.", p.character, p.host);
    if (p.newCharacter) return std::format("Joining {} as soon as your new character is ready", p.host);
    return std::format("Loading {}: joining {} as soon as the game is loaded", p.character, p.host);
}

void drawEntry(float scale, const std::optional<Pending>& pending) {
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.96f, io.DisplaySize.y * 0.60f), ImGuiCond_Always, ImVec2(1.f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoNav |
                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.f * scale, 12.f * scale));
    if (ImGui::Begin("##joinentry", nullptr, flags)) {
        ImGui::PushFont(ui::theme::titleFont());
        const bool pressed = ui::theme::button("JOIN GAME", 300.f * scale);
        ImGui::PopFont();
        if (pressed) overlay::setOpen(true);
        ImGui::TextDisabled("CO-OP WITH STEAM FRIENDS   F6 OR CLICK");
        if (pending) {
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 300.f * scale);
            warn(pendingLine(*pending, true));
            ImGui::PopTextWrapPos();
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

void drawBanner(float scale, const Pending& p) {
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.08f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f * scale, 10.f * scale));
    if (ImGui::Begin("##joinbanner", nullptr, flags)) ImGui::TextUnformatted(pendingLine(p, false).c_str());
    ImGui::End();
    ImGui::PopStyleVar();
}

void drawScreen(float scale, const std::optional<Pending>& pending) {
    const auto& io = ImGui::GetIO();
    const auto now = Clock::now();
    ImGui::SetNextWindowSize(ImVec2(620 * scale, 640 * scale), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    const auto flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav;
    if (!ImGui::Begin("Join Game", nullptr, flags)) {
        ImGui::End();
        return;
    }
    ui::theme::titleBar("JOIN GAME", "F6  CLOSE");

    if (pending) {
        warn(pendingLine(*pending, true));
        ImGui::Spacing();
        if (ui::theme::button("CANCEL", 180 * scale)) cancel("cancelled on the join screen");
        ui::theme::scanlines();
        ImGui::End();
        return;
    }

    const auto blocker = frame_pace::sessionBlocker();
    if (!blocker.empty()) warn(blocker);

    // ---- 1. Who is hosting ----
    ui::theme::section("FRIENDS HOSTING");
    if (!steam::netAvailable() || !steam::canListFriends()) {
        ImGui::TextWrapped("Steam can't list your friends' games here. Use DIRECT IP below, or accept a friend's "
                           "invite once you are in a game.");
    } else {
        if (g_friendsAt == Clock::time_point{} || now - g_friendsAt > std::chrono::milliseconds(1500)) {
            g_friends = steam::hostingFriends();
            g_friendsAt = now;
        }
        int shown = 0, unknown = 0;
        bool pickedStillThere = false;
        for (const auto& f : g_friends) {
            if (!f.known) {
                ++unknown;
                continue;
            }
            if (!f.ours) continue;
            ++shown;
            const auto why = cantJoin(f);
            const auto who = f.name.empty() ? std::string("(unnamed)") : f.name;
            const auto count = f.maxPlayers > 0 ? std::format("   {} of {} players", f.players, f.maxPlayers) : std::string();
            if (!why.empty()) {
                ImGui::TextDisabled("%s%s", who.c_str(), count.c_str());
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.f), "  %s", why.c_str());
                continue;
            }
            if (f.lobby == g_pickedLobby) pickedStillThere = true;
            if (ui::theme::option(std::format("{}{}##{}", who, count, f.lobby).c_str(), f.lobby == g_pickedLobby)) {
                g_pickedLobby = f.lobby;
                pickedStillThere = true;
            }
        }
        if (!pickedStillThere) g_pickedLobby = 0;
        if (!shown) {
            // Steam needs a moment for a lobby's details: don't say "nobody" before it had one.
            if (unknown && now - g_openedAt < std::chrono::seconds(6)) ImGui::TextDisabled("Looking...");
            else
                ImGui::TextWrapped("No friend is hosting right now. A friend hosts with HOST GAME in their Co-op window "
                                   "(F6, in game). This list refreshes by itself.");
        }
    }

    // ---- 2. Which character ----
    ui::theme::section("YOUR CHARACTER");
    const float listHeight = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 3.2f;
    if (ImGui::BeginChild("characters", ImVec2(0, std::max(listHeight, 120.f * scale)), ImGuiChildFlags_Borders)) {
        if (ui::theme::option("NEW CHARACTER", g_pickedCharacter == -1)) g_pickedCharacter = -1;
        ImGui::SameLine();
        ImGui::TextDisabled("  make one at the mirror, then straight to Sanctuary");
        for (int i = 0; i < static_cast<int>(g_characters.size()); ++i) {
            const auto& c = g_characters[static_cast<std::size_t>(i)];
            const auto label = std::format("{}   LEVEL {}##{}", c.name.empty() ? "(unnamed)" : c.name, c.level, c.id);
            if (ui::theme::option(label.c_str(), g_pickedCharacter == i)) g_pickedCharacter = i;
            ImGui::SameLine();
            ImGui::TextDisabled("  %s   %s   last saved %s", c.location.c_str(), playedText(c.playedMinutes).c_str(),
                                localDate(c.stamp).c_str());
        }
        if (!g_savesNote.empty()) ImGui::TextDisabled("%s", g_savesNote.c_str());
    }
    ImGui::EndChild();
    ImGui::TextDisabled("A saved character loads its newest save. Your friend's world is the one you play in.");

    // ---- 3. Go ----
    const steam::HostingFriend* host = nullptr;
    for (const auto& f : g_friends)
        if (f.lobby == g_pickedLobby && g_pickedLobby) host = &f;
    const bool characterOk = g_pickedCharacter == -1 ||
                             (g_pickedCharacter >= 0 && g_pickedCharacter < static_cast<int>(g_characters.size()));
    const bool ready = host && characterOk && blocker.empty();
    ImGui::BeginDisabled(!ready);
    const auto label = !host ? std::string("PICK A FRIEND")
                             : !characterOk ? std::string("PICK A CHARACTER")
                                            : std::format("JOIN {}", host->name.empty() ? "GAME" : host->name);
    if (ui::theme::button((label + "##go").c_str(), 320 * scale) && ready) go(*host, g_pickedCharacter);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ui::theme::button("DIRECT IP / DEBUG", 220 * scale)) g_classic = true;
    ui::theme::scanlines();
    ImGui::End();
}

}  // namespace

void configure(const Settings& s) { g_enabled = s.mainMenuJoin; }

bool wantsMenuCursor() { return g_wantsCursor; }

void onWindowToggled(bool open) {
    if (!open) {
        g_classic = false;
        return;
    }
    g_openedAt = Clock::now();
    g_friendsAt = {};
    if (g_enabled && atMainMenu()) scanCharacters();
    if (g_pickedCharacter >= static_cast<int>(g_characters.size())) g_pickedCharacter = -2;
}

bool draw(bool windowOpen, float scale) {
    g_wantsCursor = false;
    if (!g_enabled) return false;
    std::optional<Pending> pending;
    {
        std::scoped_lock l(g_mtx);
        if (g_pending && Clock::now() - g_pending->chosenAt > kGiveUp) {
            LOG_I(Ui, "join screen: gave up joining {} (no game was started)", g_pending->host);
            g_pending.reset();
        }
        pending = g_pending;
    }
    const bool atMenu = atMainMenu();
    if (atMenu != g_wasAtMenu) {
        g_wasAtMenu = atMenu;
        if (atMenu) LOG_I(Ui, "join screen: JOIN GAME is on the main menu (click it or press the Co-op key)");
    }
    if (!atMenu) {
        if (pending) drawBanner(scale, *pending);
        return false;
    }
    if (!windowOpen) {
        g_wantsCursor = true;
        drawEntry(scale, pending);
        return false;
    }
    if (g_classic) return false;
    drawScreen(scale, pending);
    return true;
}

void onGameStarted(bool newGame) {
    std::scoped_lock l(g_mtx);
    if (!g_pending) return;
    g_pending->started = true;
    g_pending->newCharacter = newGame;  // whichever way the player got into a game
    g_pending->readySince = {};
    LOG_I(Ui, "join screen: {} is there; joining {} once it is ready", newGame ? "the new game" : "the loaded game",
          g_pending->host);
}

void onFrame() {
    static Clock::time_point checkedAt{};
    const auto now = Clock::now();
    if (now - checkedAt < std::chrono::milliseconds(250)) return;
    checkedAt = now;
    Pending p;
    {
        std::scoped_lock l(g_mtx);
        if (!g_pending || !g_pending->started) return;
        // A new character first: the mirror, S.P.E.C.I.A.L. and the jump to Sanctuary.
        const bool busy = menuOpen("MainMenu") || menuOpen("LoadingMenu") ||
                          (g_pending->newCharacter &&
                           (intro_skip::busy() || menuOpen("LooksMenu") || menuOpen("SPECIALMenu")));
        if (busy) {
            g_pending->readySince = {};
            return;
        }
        if (g_pending->readySince == Clock::time_point{}) g_pending->readySince = now;
        if (now - g_pending->readySince < kSettle) return;
        p = *g_pending;
        g_pending.reset();
    }
    auto& coop = CoopService::get();
    if (coop.running()) {
        LOG_I(Ui, "join screen: a session is running already; not joining {}", p.host);
        return;
    }
    LOG_I(Ui, "join screen: the game is ready; joining {} (lobby {})", p.host, p.lobby);
    coop.addChatLine(std::format("* joining {} (chosen on the main menu)", p.host));
    steam::joinLobby(p.lobby);
}

}  // namespace wp::plugin::menu_join
