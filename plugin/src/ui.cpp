#include "ui.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <format>

#include <imgui.h>

#include "coop_service.h"
#include "puppets.h"
#include "main_thread.h"
#include "steam_net.h"
#include "steam_probe.h"

namespace wp::plugin::ui {
namespace {

char g_name[33] = {};
char g_address[64] = {};
char g_chat[201] = {};
int  g_port = 27015;
bool g_inited = false;
bool g_focusChat = false;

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
        case CoopStatus::Mode::Rejected: return "The host turned you away";
        case CoopStatus::Mode::Disconnected: return "Disconnected";
    }
    return "";
}

ImVec4 modeColor(CoopStatus::Mode m) {
    switch (m) {
        case CoopStatus::Mode::Hosting:
        case CoopStatus::Mode::InSession: return {0.45f, 0.85f, 0.45f, 1.f};
        case CoopStatus::Mode::Connecting: return {0.95f, 0.8f, 0.35f, 1.f};
        case CoopStatus::Mode::Rejected:
        case CoopStatus::Mode::Disconnected: return {0.95f, 0.45f, 0.4f, 1.f};
        default: return {0.8f, 0.8f, 0.8f, 1.f};
    }
}

void healthBar(float health, float width, float height) {
    const float h = std::clamp(health, 0.f, 1.f);
    const ImVec4 color = h > 0.5f ? ImVec4(0.35f, 0.8f, 0.35f, 1.f)
                       : h > 0.25f ? ImVec4(0.9f, 0.75f, 0.25f, 1.f)
                                   : ImVec4(0.9f, 0.3f, 0.25f, 1.f);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, color);
    const auto label = std::format("{:.0f}%", h * 100.f);
    ImGui::ProgressBar(h, ImVec2(width, height), label.c_str());
    ImGui::PopStyleColor();
}

void drawCoopWindow(const CoopStatus& st, float scale) {
    auto& coop = CoopService::get();
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(520 * scale, 600 * scale), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_FirstUseEver,
                            ImVec2(0.5f, 0.5f));
    if (!ImGui::Begin("Co-op  (F6 to close)", nullptr, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }

    ImGui::TextColored(modeColor(st.mode), "%s", modeText(st.mode));
    if (!st.detail.empty()) ImGui::TextWrapped("%s", st.detail.c_str());
    if (st.mode == CoopStatus::Mode::Hosting)
        ImGui::TextDisabled("Friends join with your IP and port %d (UDP, forwarded on your router).", g_port);
    ImGui::Separator();

    const bool active = st.mode == CoopStatus::Mode::Hosting || st.mode == CoopStatus::Mode::InSession ||
                        st.mode == CoopStatus::Mode::Connecting;
    if (!active) {
        ImGui::InputText("Your name", g_name, sizeof(g_name));
        ImGui::Spacing();
        ImGui::SeparatorText("Host");
        ImGui::InputInt("Port", &g_port, 0, 0);
        g_port = std::clamp(g_port, 1024, 65535);
        if (ImGui::Button("Host game", ImVec2(160 * scale, 0))) coop.host(static_cast<std::uint16_t>(g_port), g_name);
        ImGui::SeparatorText("Join");
        ImGui::InputText("Address", g_address, sizeof(g_address));
        if (ImGui::Button("Join game", ImVec2(160 * scale, 0))) coop.join(g_address, g_name);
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
                if (ImGui::Button("Invite friends", ImVec2(160 * scale, 0)))
                    main_thread::post([] { steam::openInviteDialog(); });
                ImGui::SameLine();
                ImGui::TextDisabled("opens the Steam overlay");
            } else if (steam::netAvailable()) {
                ImGui::TextDisabled("Opening a Steam lobby...");
            }
        }
        if (ImGui::Button("Leave session", ImVec2(160 * scale, 0))) coop.stop();
    }

    if (!st.party.empty()) {
        ImGui::SeparatorText("Players");
        for (const auto& m : st.party) {
            const auto label = std::format("{}{}{}", m.name.empty() ? "(unnamed)" : m.name, m.isHost ? "  [host]" : "",
                                           m.isLocal ? "  (you)" : "");
            ImGui::TextUnformatted(label.c_str());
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

    if (active) {
        // For testing: switch how stand-ins follow their players, live.
        int mode = static_cast<int>(Puppets::get().moveMode());
        ImGui::TextUnformatted("Stand-in movement:");
        ImGui::SameLine();
        bool changed = ImGui::RadioButton("Follow (animated)", &mode, static_cast<int>(MoveMode::Follow));
        ImGui::SameLine();
        changed |= ImGui::RadioButton("Path", &mode, static_cast<int>(MoveMode::Path));
        ImGui::SameLine();
        changed |= ImGui::RadioButton("Exact (slides)", &mode, static_cast<int>(MoveMode::Teleport));
        if (changed) Puppets::get().setMoveMode(static_cast<MoveMode>(mode));
    }

    ImGui::SeparatorText("Chat");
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
    ImGui::SetNextWindowBgAlpha(0.35f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                       ImGuiWindowFlags_NoSavedSettings;
    if (ImGui::Begin("##partyframes", nullptr, flags)) {
        for (const auto* m : others) {
            const auto label = std::format("{}{}{}", m->isHost ? "* " : "", m->name.empty() ? "(unnamed)" : m->name,
                                           m->sneaking ? "  [sneaking]" : "");
            ImGui::TextUnformatted(label.c_str());
            healthBar(m->health, 200.f * scale, 14.f * scale);
            ImGui::Spacing();
        }
    }
    ImGui::End();
}

}  // namespace

void draw(bool menuOpen, float scale) {
    initFields();
    ImGui::GetIO().FontGlobalScale = scale;
    const auto st = CoopService::get().status();
    if (CoopService::get().settings().partyFrames &&
        (st.mode == CoopStatus::Mode::Hosting || st.mode == CoopStatus::Mode::InSession))
        drawPartyFrames(st, scale);
    if (menuOpen) drawCoopWindow(st, scale);
}

void onMenuToggled(bool open) {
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
