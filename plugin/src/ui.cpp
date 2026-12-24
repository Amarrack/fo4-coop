#include "ui.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include <cstdio>
#include <cstring>
#include <format>
#include <utility>

#include <imgui.h>

#include "coop_service.h"
#include "diag.h"
#include "frame_pace.h"
#include "npcs.h"
#include "party_life.h"
#include "puppets.h"
#include "saves.h"
#include "main_thread.h"
#include "menu_join.h"
#include "nameplates.h"
#include "pings.h"
#include "trade.h"
#include "screen_fx.h"
#include "steam_net.h"
#include "steam_probe.h"
#include "ui_theme.h"
#include "votes.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#undef ERROR

namespace wp::plugin::ui {
namespace {

char g_name[33] = {};
char g_address[64] = {};
char g_chat[201] = {};
int  g_port = 27015;
bool g_inited = false;
bool g_focusChat = false;
bool g_debugTab = false;
char g_logFilter[64] = {};

// The report bundle is written on its own thread; this is what the Debug tab shows about it.
std::mutex  g_reportMtx;
std::string g_reportText;
std::atomic<bool> g_reportBusy = false;

void startReport() {
    if (g_reportBusy.exchange(true)) return;
    {
        std::scoped_lock lock(g_reportMtx);
        g_reportText = "Saving report...";
    }
    std::thread([] {
        std::string error;
        const auto path = diag::saveReportBundle(error);
        std::scoped_lock lock(g_reportMtx);
        g_reportText = path.empty() ? "Report failed: " + error : "Saved " + path.string();
        g_reportBusy = false;
    }).detach();
}

void drawDebugTab(float scale) {
    // Summary: build, session, links, counters (rebuilt twice a second).
    static std::string summary;
    static double summaryAt = -1.0;
    if (ImGui::GetTime() - summaryAt > 0.5) {
        summary = diag::summaryText();
        summaryAt = ImGui::GetTime();
    }
    theme::section("STATE");
    ImGui::TextWrapped("%s", summary.c_str());

    theme::section("STAND-INS");
    const auto lines = Puppets::get().debugLines();
    if (lines.empty()) ImGui::TextDisabled("none");
    for (const auto& l : lines) ImGui::TextWrapped("%s", l.c_str());

    theme::section("NPCS");
    const auto npcLines = npcs::debugLines();
    if (npcLines.empty()) ImGui::TextDisabled("none sent or followed");
    for (const auto& l : npcLines) ImGui::TextWrapped("%s", l.c_str());

    theme::section("DYING");
    const auto lifeLines = party_life::debugLines();
    if (lifeLines.empty()) ImGui::TextDisabled("not in a session");
    for (const auto& l : lifeLines) ImGui::TextWrapped("%s", l.c_str());

    theme::section("REPORT");
    if (theme::button("SAVE REPORT", 160 * scale)) startReport();
    ImGui::SameLine();
    if (theme::button("COPY SUMMARY", 160 * scale)) ImGui::SetClipboardText(diag::summaryText().c_str());
    ImGui::SameLine();
    if (theme::button("OPEN LOG FOLDER", 180 * scale)) {
        const auto folder = diag::logFolder();
        main_thread::post([folder] { ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL); });
    }
    {
        std::scoped_lock lock(g_reportMtx);
        if (!g_reportText.empty()) ImGui::TextWrapped("%s", g_reportText.c_str());
    }
    ImGui::TextDisabled("SAVE REPORT zips the logs, crash dumps, INI files and load order to send with a bug.");

    theme::section("FIXES");
    if (theme::button("FIX BLURRY SCREEN", 220 * scale)) screen_fx::requestClear("the FIX BLURRY SCREEN button");
    ImGui::TextDisabled("Switches off blur, depth of field and a forced weather left over from the skipped intro. Save afterwards.");

    theme::section("LOG LEVELS");
    static constexpr const char* kLevels[] = {"trace", "debug", "info", "warn", "error", "off"};
    if (ImGui::BeginTable("levels", 4, ImGuiTableFlags_SizingStretchSame)) {
        for (std::size_t i = 0; i < diag::kCatCount; ++i) {
            const auto cat = static_cast<diag::Cat>(i);
            ImGui::TableNextColumn();
            int cur = static_cast<int>(diag::level(cat));
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(diag::name(cat));
            ImGui::SameLine(70.f * scale);
            ImGui::SetNextItemWidth(-1.f);
            if (ImGui::Combo(std::format("##lvl{}", i).c_str(), &cur, kLevels,
                             static_cast<int>(std::size(kLevels)))) {
                diag::setLevel(cat, static_cast<LogLevel>(cur));
                LOG_I(Ui, "log level of {} set to {} from the Debug tab", diag::name(cat), kLevels[cur]);
            }
        }
        ImGui::EndTable();
    }

    theme::section("LOG");
    ImGui::SetNextItemWidth(-1.f);
    ImGui::InputTextWithHint("##logfilter", "Filter (e.g. net, gear, WARN)", g_logFilter, sizeof(g_logFilter));
    const float h = ImGui::GetContentRegionAvail().y - 4.f;
    if (ImGui::BeginChild("log", ImVec2(0, std::max(h, 120.f * scale)), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar)) {
        const std::string filter = g_logFilter;
        for (const auto& line : diag::recentLines(400)) {
            if (!filter.empty() && line.find(filter) == std::string::npos) continue;
            const bool warn = line.find("] [W] ") != std::string::npos;
            const bool err = line.find("] [E] ") != std::string::npos || line.find("] [C] ") != std::string::npos;
            if (err) ImGui::TextColored(ImVec4(0.95f, 0.38f, 0.3f, 1.f), "%s", line.c_str());
            else if (warn) ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.f), "%s", line.c_str());
            else ImGui::TextUnformatted(line.c_str());
        }
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.f) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

RE::BSTSmartPointer<RE::BSInputEnableLayer> g_inputLayer;

void initFields() {
    if (g_inited) return;
    const auto& s = CoopService::get().settings();
    std::snprintf(g_name, sizeof(g_name), "%s", s.name.c_str());
    std::snprintf(g_address, sizeof(g_address), "%s", s.address.c_str());
    g_port = s.port;
    g_inited = true;
}

const char* modeText(CoopStatus::Mode m) {
    switch (m) {
        case CoopStatus::Mode::Off: return "Not in a session";
        case CoopStatus::Mode::Hosting: return "Hosting";
        case CoopStatus::Mode::Connecting: return "Connecting...";
        case CoopStatus::Mode::InSession: return "Connected";
        case CoopStatus::Mode::Rejected: return "Could not join";
        case CoopStatus::Mode::Disconnected: return "Disconnected";
        case CoopStatus::Mode::Blocked: return "Can't start co-op yet";
        case CoopStatus::Mode::Reconnecting: return "Connection lost. Getting back in...";
    }
    return "";
}

ImVec4 modeColor(CoopStatus::Mode m) {
    switch (m) {
        case CoopStatus::Mode::Rejected:
        case CoopStatus::Mode::Blocked:
        case CoopStatus::Mode::Disconnected: return {0.95f, 0.38f, 0.3f, 1.f};
        case CoopStatus::Mode::Reconnecting: return {0.95f, 0.75f, 0.3f, 1.f};
        case CoopStatus::Mode::Off: return theme::hudVec(0.6f);
        default: return theme::hudVec(1.f);
    }
}

void healthBar(float health, float width, float height) { theme::bar(health, width, height); }

void drawCoopWindow(const CoopStatus& st, float scale) {
    auto& coop = CoopService::get();
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(520 * scale, 600 * scale), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_FirstUseEver,
                            ImVec2(0.5f, 0.5f));
    if (!ImGui::Begin("Co-op", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::End();
        return;
    }
    theme::titleBar("WASTELAND PARTY", "F6  CLOSE");
    if (theme::option("PARTY", !g_debugTab)) g_debugTab = false;
    ImGui::SameLine();
    if (theme::option("DEBUG", g_debugTab)) g_debugTab = true;
    ImGui::Separator();
    if (g_debugTab) {
        drawDebugTab(scale);
        theme::scanlines();
        ImGui::End();
        return;
    }

    ImGui::TextColored(modeColor(st.mode), "STATUS: %s", modeText(st.mode));
    if (!st.detail.empty()) ImGui::TextWrapped("%s", st.detail.c_str());
    if (st.mode == CoopStatus::Mode::Hosting)
        ImGui::TextDisabled("Friends join with your IP and port %d (UDP, forwarded on your router).", g_port);
    ImGui::Separator();

    const bool active = st.mode == CoopStatus::Mode::Hosting || st.mode == CoopStatus::Mode::InSession ||
                        st.mode == CoopStatus::Mode::Connecting || st.mode == CoopStatus::Mode::Reconnecting;
    if (!active) {
        // Said before the buttons are pressed, not only after.
        if (st.mode != CoopStatus::Mode::Blocked) {
            if (const auto why = frame_pace::sessionBlocker(); !why.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.75f, 0.3f, 1.f));
                ImGui::TextWrapped("%s", why.c_str());
                ImGui::PopStyleColor();
            }
        }
        theme::section("CHARACTER");
        ImGui::InputText("Name", g_name, sizeof(g_name));
        ImGui::TextDisabled("What other players see over your character. Saved for next time.");
        ImGui::Spacing();
        theme::section("HOST");
        ImGui::InputInt("Port", &g_port, 0, 0);
        g_port = std::clamp(g_port, 1024, 65535);
        if (theme::button("HOST GAME", 180 * scale)) {
            coop.remember(g_name, "", static_cast<std::uint16_t>(g_port));
            coop.host(static_cast<std::uint16_t>(g_port), g_name);
        }
        theme::section("JOIN");
        ImGui::InputText("Address", g_address, sizeof(g_address));
        if (theme::button("JOIN GAME", 180 * scale)) {
            coop.remember(g_name, g_address, 0);
            coop.join(g_address, g_name);
        }
        ImGui::Spacing();
        const auto& steamInfo = steam::probe();
        if (!steamInfo.loaded) {
            ImGui::TextDisabled("Steam not found: direct IP only.");
        } else {
            if (steam::netAvailable())
                ImGui::TextWrapped("Steam: host a game, then invite friends from here. To join, accept a "
                                   "friend's invite in the Steam overlay (Shift+Tab) or use Join Game on "
                                   "their name in your friends list.");
            else
                ImGui::TextDisabled("Steam %s: invites and relay unavailable; direct IP only.",
                                    steamInfo.dllVersion.c_str());
        }
    } else {
        if (st.mode == CoopStatus::Mode::Hosting || (st.mode == CoopStatus::Mode::InSession && !st.party.empty() && st.party.front().isHost)) {
            if (steam::inLobby()) {
                if (theme::button("INVITE FRIENDS", 180 * scale))
                    main_thread::post([] { steam::openInviteDialog(); });
                ImGui::SameLine();
                ImGui::TextDisabled("opens the Steam overlay");
            } else if (steam::netAvailable()) {
                ImGui::TextDisabled("Opening a Steam lobby...");
            }
        }
        if (theme::button("LEAVE SESSION", 180 * scale)) coop.stop();
    }

    if (!st.party.empty()) {
        theme::section("PLAYERS");
        for (const auto& m : st.party) {
            const auto label = std::format("{}{}{}", m.name.empty() ? "(unnamed)" : m.name, m.isHost ? "  [host]" : "",
                                           m.isLocal ? "  (you)" : "");
            ImGui::TextUnformatted(label.c_str());
            if (!m.isLocal && trade::enabled()) {
                ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.38f);
                ImGui::PushID(static_cast<int>(m.id));
                if (theme::button("TRADE")) trade::ask(m.id);
                ImGui::PopID();
            }
            ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.55f);
            healthBar(m.health, -1.f, 0.f);
        }
        if (st.hostDifficulty != 255) {
            ImGui::Text("Session difficulty: %s (the host's)", difficultyName(st.hostDifficulty));
            if (st.ownDifficulty != 255 && st.ownDifficulty != st.hostDifficulty)
                ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.f), "Your save is on %s.",
                                   difficultyName(st.ownDifficulty));
        }
    }

    // What keeps this session's progress: the co-op saves the mod writes (saves.h).
    if (active) {
        if (const auto join = saves::joinLine(); !join.empty()) ImGui::TextWrapped("%s", join.c_str());
        if (const auto line = saves::statusLine(); !line.empty()) ImGui::TextDisabled("%s", line.c_str());
        if (st.party.size() > 1 && theme::button("SAVE NOW", 180 * scale)) saves::saveNow();
    }

    // The party vote on a story choice that cannot be undone (votes.h): answer here too,
    // and what is held back, with a way to ask again.
    {
        const auto vote = votes::panel();
        const auto heldNow = votes::held();
        if (vote.open || !heldNow.empty()) theme::section("PARTY VOTE");
        if (vote.open) {
            ImGui::TextWrapped("%s: %s", vote.asker.c_str(), vote.text.c_str());
            ImGui::Text("Yes %d   No %d   %d s left", vote.yes, vote.no, vote.secondsLeft);
            if (theme::button("VOTE YES", 140 * scale)) votes::answer(true);
            ImGui::SameLine();
            if (theme::button("VOTE NO", 140 * scale)) votes::answer(false);
            if (vote.mine >= 0) {
                ImGui::SameLine();
                ImGui::TextDisabled(vote.mine ? "you said yes" : "you said no");
            }
        }
        for (const auto& h : heldNow) {
            ImGui::PushID(static_cast<int>(h.quest ^ (static_cast<std::uint32_t>(h.stage) << 16)));
            ImGui::TextWrapped("Held back: %s (%s)", h.text.c_str(), h.state.c_str());
            if (h.canAsk && theme::button(votes::inSession() && st.party.size() > 1 ? "ASK THE PARTY AGAIN" : "DO IT NOW",
                                          220 * scale))
                votes::askAgain(h.quest, h.stage);
            ImGui::PopID();
        }
    }

    if (active) {
        // For testing: switch how stand-ins follow their players, live.
        int mode = static_cast<int>(Puppets::get().moveMode());
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("STAND-IN MOVEMENT");
        ImGui::SameLine();
        bool changed = false;
        const std::pair<const char*, MoveMode> choices[] = {
            {"EXACT", MoveMode::Teleport}, {"WALK (OLD)", MoveMode::Path}};
        for (const auto& [label, m] : choices) {
            if (theme::option(label, mode == static_cast<int>(m))) {
                mode = static_cast<int>(m);
                changed = true;
            }
            ImGui::SameLine();
        }
        ImGui::NewLine();
        if (changed) Puppets::get().setMoveMode(static_cast<MoveMode>(mode));
    }

    theme::section("CHAT");
    const float chatHeight = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() - 4.f;
    if (ImGui::BeginChild("chatlog", ImVec2(0, std::max(chatHeight, 60.f * scale)), ImGuiChildFlags_Borders)) {
        for (const auto& line : st.chat) ImGui::TextWrapped("%s", line.c_str());
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.f) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    if (g_focusChat) {
        ImGui::SetKeyboardFocusHere();
        g_focusChat = false;
    }
    ImGui::BeginDisabled(!active);
    ImGui::SetNextItemWidth(-1.f);
    if (ImGui::InputTextWithHint("##chat", "Type a message, Enter to send", g_chat, sizeof(g_chat),
                                 ImGuiInputTextFlags_EnterReturnsTrue)) {
        coop.sendChat(g_chat);
        g_chat[0] = '\0';
        g_focusChat = true;
    }
    ImGui::EndDisabled();
    theme::scanlines();
    ImGui::End();
}

// Other players' names and health, down the left edge, while in a session.
void drawPartyFrames(const CoopStatus& st, float scale) {
    std::vector<const PartyMember*> others;
    for (const auto& m : st.party)
        if (!m.isLocal) others.push_back(&m);
    if (others.empty()) return;

    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(16.f * scale, io.DisplaySize.y * 0.30f));
    ImGui::SetNextWindowBgAlpha(0.0f);  // HUD-style: text and bars over the game
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                       ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##partyframes", nullptr, flags)) {
        for (const auto* m : others) {
            const auto label = std::format("{}{}{}{}{}", m->isHost ? "* " : "", m->name.empty() ? "(unnamed)" : m->name,
                                           m->down ? "  [DOWN]" : "", m->sneaking && !m->down ? "  [HIDDEN]" : "",
                                           !m->elsewhere ? std::string()
                                           : m->where.empty() ? std::string("  [ELSEWHERE]")
                                                              : std::format("  [IN {}]", m->where));
            ImGui::TextUnformatted(label.c_str());
            healthBar(m->health, 200.f * scale, 14.f * scale);
            ImGui::Spacing();
        }
    }
    ImGui::End();
}

// Dying in co-op: "you are down", "revive X", "regrouping" (see party_life.h), low in the
// middle of the screen.
void drawLifeBanner(float scale) {
    const auto b = party_life::banner();
    if (b.title.empty() && b.line.empty()) return;
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.70f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                       ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f * scale, 12.f * scale));
    if (ImGui::Begin("##lifebanner", nullptr, flags)) {
        if (!b.title.empty()) {
            ImGui::SetWindowFontScale(1.5f);
            ImGui::TextUnformatted(b.title.c_str());
            ImGui::SetWindowFontScale(1.0f);
        }
        if (!b.line.empty()) ImGui::TextUnformatted(b.line.c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

// The party vote (votes.h): the question, the count and the time left, top middle, for as
// long as the vote is open; its outcome for a few seconds after.
void drawVotePanel(float scale) {
    const auto v = votes::panel();
    if (!v.open && v.result.empty()) return;
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.16f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.70f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                       ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.f * scale, 12.f * scale));
    if (ImGui::Begin("##partyvote", nullptr, flags)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 520.f * scale);
        if (v.open) {
            ImGui::SetWindowFontScale(1.5f);
            ImGui::TextUnformatted("PARTY VOTE");
            ImGui::SetWindowFontScale(1.0f);
            ImGui::TextWrapped("%s %s to:", v.asker.c_str(), v.asker == "You" ? "want" : "wants");
            ImGui::TextWrapped("%s", v.text.empty() ? "..." : v.text.c_str());
            ImGui::Spacing();
            ImGui::Text("Yes %d    No %d    %d s left", v.yes, v.no, v.secondsLeft);
            if (v.mine < 0) ImGui::Text("[%s] yes    [%s] no", v.keyYes.c_str(), v.keyNo.c_str());
            else ImGui::Text("You said %s.  [%s] yes    [%s] no", v.mine ? "yes" : "no", v.keyYes.c_str(), v.keyNo.c_str());
            ImGui::TextDisabled(v.host ? "Most votes win. A tie goes your way, as the host."
                                       : "Most votes win. The host decides a tie. No answer is not counted.");
        } else {
            ImGui::TextWrapped("%s", v.result.c_str());
        }
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

}  // namespace

void draw(bool menuOpen, float scale) {
    initFields();
    theme::update();
    ImGui::GetIO().FontGlobalScale = theme::fontScale(scale);
    const auto st = CoopService::get().status();
    nameplates::draw(st, scale);
    pings::draw(st, scale);
    if (CoopService::get().settings().partyFrames &&
        (st.mode == CoopStatus::Mode::Hosting || st.mode == CoopStatus::Mode::InSession))
        drawPartyFrames(st, scale);
    drawLifeBanner(scale);
    // The trade window takes the place of the Co-op window while a trade is open.
    const bool trading = trade::draw(st, scale, menuOpen);
    drawVotePanel(scale);
    // On the main menu the Join Game screen stands in for the Co-op window (menu_join.h).
    const bool joinScreen = menu_join::draw(menuOpen, scale);
    if (menuOpen && !trading && !joinScreen) drawCoopWindow(st, scale);
}

bool wantsMenuCursor() { return menu_join::wantsMenuCursor(); }

void onMenuToggled(bool open) {
    menu_join::onWindowToggled(open);
    // While the window is open, the game ignores movement, looking, attacks and menus,
    // so typing a name or a chat line doesn't also walk the character around.
    auto* mgr = RE::BSInputEnableManager::GetSingleton();
    if (!mgr) return;
    if (!g_inputLayer) mgr->AllocateNewLayer(g_inputLayer, "WastelandParty Co-op window");
    if (!g_inputLayer) return;
    mgr->EnableUserEvent(g_inputLayer->layerID, RE::UserEvents::USER_EVENT_FLAG::kAll, !open,
                         RE::UserEvents::SENDER_ID::kMenu);
    if (open) g_focusChat = false;
}

}  // namespace wp::plugin::ui
