#include "nameplates.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include <imgui.h>

#include "diag.h"
#include "puppets.h"
#include "suit.h"
#include "status.h"
#include "ui_theme.h"

namespace wp::plugin::nameplates {
namespace {

constexpr float kUnitsPerMeter = 70.f;
constexpr float kAboveHead = 24.f;     // units above the head bone (about a third of a meter)
constexpr float kStandingHead = 120.f; // head height above the feet when the bone isn't found

// Menus that cover the world or the HUD: no plates while one is open.
constexpr const char* kHidingMenus[] = {
    "PipboyMenu",    "PauseMenu",    "LoadingMenu",      "MainMenu",     "ContainerMenu", "BarterMenu",
    "ExamineMenu",   "LooksMenu",    "TerminalMenu",     "BookMenu",     "Console",       "SPECIALMenu",
    "LevelUpMenu",   "CookingMenu",  "LockpickingMenu",  "SleepWaitMenu", "PowerArmorModMenu", "CreditsMenu",
};

struct Plate {
    PlayerId     owner = kNoPlayer;
    RE::NiPoint3 head;    // world position just above the head
    float        meters = 0.f;
    int          core = -1;  // fusion core charge of its power armor in percent, -1 = none to show
};

std::atomic<bool> g_enabled = true;
std::atomic<float> g_fadeStart = 20.f;
std::atomic<float> g_fadeEnd = 60.f;

std::mutex         g_mtx;
std::vector<Plate> g_plates;     // guarded by g_mtx
bool               g_hidden = true;
int                g_logged = 0;  // a few log lines when plates first show, for test reports

bool menuCovers() {
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return true;
    static std::vector<RE::BSFixedString> names = [] {
        std::vector<RE::BSFixedString> v;
        for (const char* n : kHidingMenus) v.emplace_back(n);
        return v;
    }();
    for (const auto& n : names)
        if (ui->GetMenuOpen(n)) return true;
    return false;
}

RE::NiPoint3 headOf(RE::Actor* actor) {
    const RE::NiPoint3 feet = actor->data.location;
    auto* root = actor->Get3D();
    static const RE::BSFixedString kHead{"HEAD"};
    if (auto* head = root ? root->GetObjectByName(kHead) : nullptr) {
        // The bone's place is from the last animation update; the body may have been moved
        // since (stand-ins are placed every frame), so carry the offset over to where it is now.
        const auto off = head->world.translate - root->world.translate;
        if (std::abs(off.z) < 400.f) return {feet.x + off.x, feet.y + off.y, feet.z + off.z + kAboveHead};
    }
    return {feet.x, feet.y, feet.z + kStandingHead + kAboveHead};
}

// 1 up to fadeStart, 0 at fadeEnd and beyond.
float fadeFor(float meters) {
    const float start = g_fadeStart.load();
    const float end = std::max(g_fadeEnd.load(), start + 0.1f);
    if (meters <= start) return 1.f;
    if (meters >= end) return 0.f;
    const float t = (meters - start) / (end - start);
    return 1.f - t * t * (3.f - 2.f * t);  // smoothstep, so it doesn't pop at either end
}

ImU32 withAlpha(ImU32 c, float a) {
    const auto base = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xFF);
    const auto alpha = static_cast<ImU32>(std::clamp(base * a, 0.f, 255.f));
    return (c & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
}

void textShadowed(ImDrawList* dl, ImFont* font, float size, ImVec2 at, ImU32 col, float alpha, const char* text) {
    const ImU32 shadow = IM_COL32(0, 0, 0, static_cast<int>(200 * alpha));
    dl->AddText(font, size, ImVec2(at.x + 1.f, at.y + 1.f), shadow, text);
    dl->AddText(font, size, at, col, text);
}

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.nameplates;
    g_fadeStart = std::max(0.f, s.nameplateFadeStart);
    g_fadeEnd = std::max(s.nameplateFadeEnd, s.nameplateFadeStart + 0.1f);
    LOG_I(Ui, "nameplates: {} (full up to {:.0f} m, gone at {:.0f} m)", s.nameplates ? "on" : "off", g_fadeStart.load(),
          g_fadeEnd.load());
}

void onFrame() {
    if (!g_enabled) return;
    std::vector<Plate> plates;
    auto* player = RE::PlayerCharacter::GetSingleton();
    const bool hidden = !player || !player->parentCell || menuCovers();
    if (!hidden) {
        const auto me = player->data.location;
        for (const auto& [owner, actor] : Puppets::get().bodies()) {
            Plate p;
            p.owner = owner;
            p.head = headOf(actor);
            const auto d = actor->data.location - me;
            p.meters = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) / kUnitsPerMeter;
            p.core = suit::coreOf(owner);
            if (p.meters < g_fadeEnd.load()) plates.push_back(p);
        }
    }
    std::scoped_lock lock(g_mtx);
    g_plates = std::move(plates);
    g_hidden = hidden;
}

void draw(const CoopStatus& st, float scale) {
    if (!g_enabled) return;
    if (st.mode != CoopStatus::Mode::Hosting && st.mode != CoopStatus::Mode::InSession) return;
    std::vector<Plate> plates;
    {
        std::scoped_lock lock(g_mtx);
        if (g_hidden || g_plates.empty()) return;
        plates = g_plates;
    }
    auto* cam = RE::Main::WorldRootCamera();
    if (!cam) return;
    // The camera as it is now, copied so one frame uses one view.
    float m[4][4];
    std::memcpy(m, cam->worldToCam, sizeof(m));
    const RE::NiRect<float> port = cam->port;

    const auto& io = ImGui::GetIO();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    auto* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float baseText = font->FontSize * io.FontGlobalScale;

    // Far plates first, so nearer ones are drawn on top of them.
    std::sort(plates.begin(), plates.end(), [](const Plate& a, const Plate& b) { return a.meters > b.meters; });
    for (const auto& p : plates) {
        const PartyMember* who = nullptr;
        for (const auto& member : st.party)
            if (member.id == p.owner && !member.isLocal) who = &member;
        if (!who || who->elsewhere) continue;
        const float alpha = fadeFor(p.meters);
        if (alpha <= 0.01f) continue;

        float x = 0.f, y = 0.f, z = 0.f;
        if (!RE::NiCamera::WorldPtToScreenPt3(m, port, p.head, x, y, z, 1e-5f) || z < 0.f) continue;  // behind us
        // Into 0..1 of the camera's port (normally left 0, right 1, top 1, bottom 0: it counts
        // up from the bottom), then pixels, counting down from the top.
        const float pw = port.right - port.left, ph = port.top - port.bottom;
        const float nx = std::abs(pw) > 1e-4f ? (x - port.left) / pw : x;
        const float ny = std::abs(ph) > 1e-4f ? (y - port.bottom) / ph : y;
        const float sx = nx * W;
        const float sy = (1.f - ny) * H;
        if (sx < -200.f || sx > W + 200.f || sy < -100.f || sy > H + 100.f) continue;

        // A little smaller with distance: full size up to 5 m, 70% at the fade's end.
        const float far = std::clamp((p.meters - 5.f) / std::max(g_fadeEnd.load() - 5.f, 1.f), 0.f, 1.f);
        const float size = 1.f - 0.3f * far;
        const float textSize = baseText * size;
        const float barW = 110.f * scale * size;
        const float barH = std::max(4.f, 7.f * scale * size);
        const float gap = 3.f * scale * size;

        const bool down = who->down;
        const float health = std::clamp(who->health, 0.f, 1.f);
        const bool low = down || health <= 0.25f;
        const ImU32 red = IM_COL32(230, 70, 50, 255);

        std::string label = who->name.empty() ? "(unnamed)" : who->name;
        if (down) label += "  DOWN";
        const ImVec2 ts = font->CalcTextSizeA(textSize, FLT_MAX, 0.f, label.c_str());

        // Bar's bottom edge at the projected point, name above it.
        const float barTop = sy - barH;
        const float textTop = barTop - gap - ts.y;
        textShadowed(dl, font, textSize, ImVec2(std::round(sx - ts.x * 0.5f), std::round(textTop)),
                     withAlpha(down ? red : ui::theme::hud(1.f), alpha), alpha, label.c_str());

        const float x0 = std::round(sx - barW * 0.5f), x1 = x0 + barW;
        const float y0 = std::round(barTop), y1 = y0 + barH;
        const float pad = std::max(1.f, std::round(scale));
        dl->AddRectFilled(ImVec2(x0 - pad, y0 - pad), ImVec2(x1 + pad, y1 + pad), IM_COL32(0, 0, 0, static_cast<int>(150 * alpha)));
        dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), ui::theme::hudDim(0.6f * alpha));
        // Its status (status.h): radiation takes the far end of the bar, as on the game's own
        // HUD, and a smaller line under the bar names crippled limbs, addictions and illnesses.
        const auto condition = status::plateOf(p.owner);
        const float radW = barW * std::clamp(condition.rads, 0.f, 1.f);
        if (health > 0.f)
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + std::min(barW * health, barW - radW), y1),
                              withAlpha(low ? red : ui::theme::hud(1.f), alpha));
        if (radW >= 1.f) dl->AddRectFilled(ImVec2(x1 - radW, y0), ImVec2(x1, y1), IM_COL32(150, 30, 20, static_cast<int>(230 * alpha)));
        if (!condition.line.empty()) {
            const float small = textSize * 0.8f;
            const ImVec2 ls = font->CalcTextSizeA(small, FLT_MAX, 0.f, condition.line.c_str());
            textShadowed(dl, font, small, ImVec2(std::round(sx - ls.x * 0.5f), std::round(y1 + gap)),
                         withAlpha(IM_COL32(235, 190, 90, 255), alpha), alpha, condition.line.c_str());
        }

        // In power armor: the fusion core's charge as a thinner bar under the health bar
        // (amber, red from 10% down), with "CORE" and the percent beside it up close.
        if (p.core >= 0) {
            const float coreH = std::max(2.f, 3.f * scale * size);
            const float cy0 = y1 + pad + std::max(1.f, std::round(scale)), cy1 = cy0 + coreH;
            const float charge = std::clamp(static_cast<float>(p.core) / 100.f, 0.f, 1.f);
            const ImU32 amber = IM_COL32(240, 190, 60, 255);
            dl->AddRectFilled(ImVec2(x0 - pad, cy0 - pad), ImVec2(x1 + pad, cy1 + pad), IM_COL32(0, 0, 0, static_cast<int>(150 * alpha)));
            if (charge > 0.f)
                dl->AddRectFilled(ImVec2(x0, cy0), ImVec2(x0 + barW * charge, cy1), withAlpha(p.core <= 10 ? red : amber, alpha));
            if (p.meters < 12.f) {
                const std::string coreText = std::format("CORE {}%", p.core);
                const float small = textSize * 0.75f;
                const ImVec2 cs = font->CalcTextSizeA(small, FLT_MAX, 0.f, coreText.c_str());
                textShadowed(dl, font, small, ImVec2(std::round(sx - cs.x * 0.5f), std::round(cy1 + gap)),
                             withAlpha(p.core <= 10 ? red : amber, alpha), alpha, coreText.c_str());
            }
        }

        if (g_logged < 3) {
            ++g_logged;
            LOG_I(Ui, "nameplates: showing '{}' at {:.1f} m (screen {:.0f},{:.0f} of {:.0f}x{:.0f}, depth {:.3f}, camera port "
                      "{:.2f}/{:.2f}/{:.2f}/{:.2f}, health {:.0f}%, alpha {:.2f})",
                  who->name, p.meters, sx, sy, W, H, z, port.left, port.right, port.top, port.bottom, health * 100.f, alpha);
        }
    }
}

}  // namespace wp::plugin::nameplates
