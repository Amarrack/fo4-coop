#include "pings.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>

#include <imgui.h>

#include "anim_drive.h"
#include "crash_log.h"
#include "diag.h"
#include "npcs.h"
#include "overlay.h"
#include "puppets.h"
#include "ui_theme.h"

namespace wp::plugin::pings {
namespace {

using clock = std::chrono::steady_clock;
constexpr float kUnitsPerMeter = 70.f;
constexpr int   kMaxPerPlayer = 3;
constexpr auto  kHoldToClear = std::chrono::milliseconds(500);

struct Mark {
    PlayerId          owner = kNoPlayer;
    PingKind          kind = PingKind::Spot;
    std::uint32_t     ref = 0;      // OUR id of the actor or thing, 0 = a spot
    std::uint32_t     area = 0;
    RE::NiPoint3      pos;
    std::string       label;        // what was marked ("Raider Scum"), may be empty
    clock::time_point at{};
};

// What the render thread draws.
struct Shown {
    PlayerId     owner = kNoPlayer;
    PingKind     kind = PingKind::Spot;
    RE::NiPoint3 pos;
    std::string  label;
    float        meters = 0.f;
    float        left = 1.f;   // 1 = just set, 0 = about to go
};

std::atomic<bool>  g_on = true;
std::atomic<int>   g_key = 0x47;
std::atomic<float> g_seconds = 30.f;
std::atomic<float> g_range = 200.f;
std::atomic<bool>  g_ray = true;
std::atomic<PlayerId> g_we = kNoPlayer;
std::atomic<bool>  g_host = false;

std::mutex             g_mtx;
std::vector<PartyPing> g_out;       // guarded by g_mtx
std::vector<Shown>     g_shown;     // guarded by g_mtx
RE::NiPoint3           g_eye;       // guarded by g_mtx: our character, for off-screen directions
float                  g_yaw = 0.f; // guarded by g_mtx
bool                   g_hidden = true;

// Game thread only.
std::vector<Mark>  g_marks;
bool               g_keyWas = false;
bool               g_cleared = false;
clock::time_point  g_keyDownAt{};
int                g_logs = 0;

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    const auto name = base ? RE::TESFullName::GetFullName(*base) : std::string_view{};
    return std::string(name);
}

bool dead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

// Is this actor an enemy of our own character, by the game's own answer?
bool hostileToUs(RE::Actor* a, RE::PlayerCharacter* player) {
    static const bool known = crash_log::knowsId(RE::ID::Actor::GetHostileToActor.id());
    return known && a && player && a->GetHostileToActor(player);
}

RE::TESObjectREFR* refOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? ref : nullptr;
}

// The game's own ray pick: how far along start -> end the first thing in the way is (0..1),
// or above 1 when nothing is. Needs five game functions the Address Library has to know.
bool rayKnown() {
    static const bool known = [] {
        const bool ok = crash_log::knowsId(RE::ID::bhkPickData::ctor.id()) && crash_log::knowsId(RE::ID::bhkPickData::SetStartEnd.id()) &&
                        crash_log::knowsId(RE::ID::bhkPickData::HasHit.id()) &&
                        crash_log::knowsId(RE::ID::bhkPickData::GetHitFraction.id()) &&
                        crash_log::knowsId(RE::ID::TESObjectCELL::Pick.id());
        if (!ok) LOG_W(Sync, "pings: the Address Library lacks the game's ray pick; spots are marked by a rough guess instead");
        return ok;
    }();
    return known;
}

float rayFraction(RE::TESObjectCELL* cell, const RE::NiPoint3& start, const RE::NiPoint3& end) {
    if (!g_ray.load() || !cell || !rayKnown()) return 2.f;
    RE::bhkPickData pick;
    pick.SetStartEnd(start, end);
    (void)cell->Pick(pick);
    if (!pick.HasHit()) return 2.f;
    const float f = pick.GetHitFraction();
    return f >= 0.f && f <= 1.f ? f : 2.f;
}

void add(Mark m) {
    // The same actor marked again, or more than three by one player: the older one goes.
    std::erase_if(g_marks, [&](const Mark& o) { return o.owner == m.owner && m.ref && o.ref == m.ref; });
    int count = 0;
    for (const auto& o : g_marks) count += o.owner == m.owner;
    while (count >= kMaxPerPlayer) {
        const auto oldest = std::find_if(g_marks.begin(), g_marks.end(), [&](const Mark& o) { return o.owner == m.owner; });
        if (oldest == g_marks.end()) break;
        g_marks.erase(oldest);
        --count;
    }
    g_marks.push_back(std::move(m));
}

void send(PartyPing p) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 32) g_out.push_back(p);
}

// The ping key was tapped: what is our character looking at?
void pingNow(RE::PlayerCharacter* player) {
    auto* cam = RE::Main::WorldRootCamera();
    const RE::NiPoint3 eye = cam ? cam->world.translate : RE::NiPoint3{player->data.location.x, player->data.location.y,
                                                                         player->data.location.z + 120.f};
    const float pitch = player->data.angle.x, yaw = player->data.angle.z;
    const RE::NiPoint3 dir{std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch)};
    const float reach = (std::max)(10.f, g_range.load()) * kUnitsPerMeter;

    // The nearest actor the line of sight passes through (within about its body's width).
    RE::Actor*   hit = nullptr;
    float        hitAlong = reach;
    for (const auto id : anim_drive::liveActors(3000)) {
        auto* ref = refOf(id);
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (!actor || actor == player || dead(actor) || !actor->Get3D()) continue;
        RE::NiPoint3 mid = actor->data.location;
        mid.z += 60.f;
        const RE::NiPoint3 to = mid - eye;
        const float along = to.x * dir.x + to.y * dir.y + to.z * dir.z;
        if (along < 50.f || along > hitAlong) continue;
        const RE::NiPoint3 off{to.x - dir.x * along, to.y - dir.y * along, (to.z - dir.z * along) * 0.6f};  // bodies are tall
        const float miss = std::sqrt(off.x * off.x + off.y * off.y + off.z * off.z);
        if (miss > 45.f + along * 0.015f) continue;
        hit = actor;
        hitAlong = along;
    }
    // A stand-in of another player is no enemy to mark.
    if (hit)
        for (const auto& [owner, body] : Puppets::get().bodies())
            if (body == hit) hit = nullptr;

    // Where the line of sight ends on the world itself. Started a little ahead, so the
    // third-person camera doesn't pick our own character.
    const RE::NiPoint3 start{eye.x + dir.x * 120.f, eye.y + dir.y * 120.f, eye.z + dir.z * 120.f};
    const RE::NiPoint3 end{eye.x + dir.x * reach, eye.y + dir.y * reach, eye.z + dir.z * reach};
    const float frac = rayFraction(player->parentCell, start, end);
    float wallAlong = frac <= 1.f ? 120.f + (reach - 120.f) * frac : -1.f;
    const bool picked = wallAlong >= 0.f;
    if (!picked) {
        // No pick: where the line meets the level of our feet, else 30 m ahead.
        const float down = eye.z - player->data.location.z;
        wallAlong = dir.z < -0.05f && down > 0.f ? (std::min)(down / -dir.z, reach) : (std::min)(30.f * kUnitsPerMeter, reach);
    }
    // An actor behind a wall is not what we are looking at.
    if (hit && picked && wallAlong + 80.f < hitAlong) hit = nullptr;

    Mark m;
    m.owner = g_we.load();
    m.area = areaOf(player);
    m.at = clock::now();
    PartyPing p;
    p.area = m.area;
    if (hit) {
        m.kind = hostileToUs(hit, player) ? PingKind::Enemy : PingKind::Friend;
        m.ref = hit->GetFormID();
        m.pos = hit->data.location;
        m.pos.z += 130.f;
        m.label = nameOfRef(hit);
        p.ref = npcs::hostIdOf(m.ref, g_host.load());
    } else {
        m.kind = PingKind::Spot;
        m.pos = {eye.x + dir.x * wallAlong, eye.y + dir.y * wallAlong, eye.z + dir.z * wallAlong};
    }
    p.kind = m.kind;
    p.pos = {m.pos.x, m.pos.y, m.pos.z};
    if (g_logs < 200) {
        ++g_logs;
        const float meters = (hit ? hitAlong : wallAlong) / kUnitsPerMeter;
        if (hit)
            LOG_I(Sync, "pings: we marked {:08X} '{}' ({}, {:.0f} m away; the host's id for it {:08X}); telling the others",
                  m.ref, m.label, m.kind == PingKind::Enemy ? "hostile" : "not hostile", meters, p.ref);
        else
            LOG_I(Sync, "pings: we marked a spot {:.0f} m away at ({:.0f}, {:.0f}, {:.0f}) ({}); telling the others", meters,
                  m.pos.x, m.pos.y, m.pos.z,
                  picked ? "where the line of sight ends" : "a guess: the ray pick is off, unknown or hit nothing");
    }
    add(std::move(m));
    send(p);
}

ImU32 withAlpha(ImU32 c, float a) {
    const auto base = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xFF);
    const auto alpha = static_cast<ImU32>(std::clamp(base * a, 0.f, 255.f));
    return (c & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
}

void textShadowed(ImDrawList* dl, ImFont* font, float size, ImVec2 at, ImU32 col, float alpha, const char* text) {
    dl->AddText(font, size, ImVec2(at.x + 1.f, at.y + 1.f), IM_COL32(0, 0, 0, static_cast<int>(200 * alpha)), text);
    dl->AddText(font, size, at, col, text);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.pings;
    g_key = s.pingKey > 0 ? s.pingKey : 0x47;
    g_seconds = (std::max)(2.f, s.pingSeconds);
    g_range = s.pingRange;
    g_ray = s.pingRay;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "pings: {} (key {:X}, shown {:.0f} s, reach {:.0f} m, ray pick {})", s.pings ? "on" : "off (pings = 0)",
              g_key.load(), g_seconds.load(), g_range.load(), s.pingRay ? 1 : 0);
    }
}

void setRole(PlayerId we, bool host) {
    g_we = we;
    g_host = host;
}

std::vector<PartyPing> take() {
    std::scoped_lock lock(g_mtx);
    std::vector<PartyPing> out;
    out.swap(g_out);
    return out;
}

void apply(const PartyPing& p) {
    if (!g_on) return;
    if (p.kind == PingKind::Clear) {
        std::erase_if(g_marks, [&](const Mark& m) { return m.owner == p.player; });
        return;
    }
    Mark m;
    m.owner = p.player;
    m.kind = p.kind;
    m.area = p.area;
    m.pos = {p.pos.x, p.pos.y, p.pos.z};
    m.at = clock::now();
    if (p.ref) {
        m.ref = npcs::ourIdOf(p.ref, g_host.load());
        if (auto* ref = refOf(m.ref)) {
            m.label = nameOfRef(ref);
            // Hostile or not is each player's own matter (a settler is no enemy of ours
            // because another player shot one).
            if (auto* actor = ref->As<RE::Actor>(); actor && p.kind != PingKind::Thing)
                m.kind = hostileToUs(actor, RE::PlayerCharacter::GetSingleton()) ? PingKind::Enemy : PingKind::Friend;
        } else {
            m.ref = 0;  // not in our game (yet): the marker stays where it was set
        }
    }
    if (g_logs < 200) {
        ++g_logs;
        LOG_I(Sync, "pings: player {} marked {} at ({:.0f}, {:.0f}, {:.0f}) in area {:08X}", static_cast<int>(p.player),
              p.ref ? std::format("{:08X} (ours {:08X} '{}')", p.ref, m.ref, m.label) : std::string("a spot"), p.pos.x, p.pos.y,
              p.pos.z, p.area);
    }
    add(std::move(m));
}

void onFrame() {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    const bool running = CoopService::get().running() && g_we.load() != kNoPlayer;
    if (!running || !player || !player->parentCell) {
        g_keyWas = false;
        std::scoped_lock lock(g_mtx);
        g_shown.clear();
        g_hidden = true;
        return;
    }
    const auto now = clock::now();
    const auto* ui = RE::UI::GetSingleton();
    const bool typing = overlay::isOpen() || (ui && ui->menuMode != 0);

    // The key: a tap marks (on release), holding it takes our marks away.
    const bool held = !typing && overlay::keyHeld(g_key.load());
    if (held && !g_keyWas) {
        g_keyDownAt = now;
        g_cleared = false;
    } else if (held && !g_cleared && now - g_keyDownAt > kHoldToClear) {
        g_cleared = true;
        const auto we = g_we.load();
        const auto before = g_marks.size();
        std::erase_if(g_marks, [&](const Mark& m) { return m.owner == we; });
        PartyPing p;
        p.kind = PingKind::Clear;
        send(p);
        LOG_I(Sync, "pings: we took our {} markers away", before - g_marks.size());
    } else if (!held && g_keyWas && !g_cleared) {
        pingNow(player);
    }
    g_keyWas = held;

    // Where each marker is now; the ones whose time is up or whose actor died go.
    const float life = g_seconds.load();
    const auto ourArea = areaOf(player);
    std::vector<Shown> shown;
    for (auto it = g_marks.begin(); it != g_marks.end();) {
        const float age = std::chrono::duration<float>(now - it->at).count();
        bool gone = age > life;
        if (!gone && it->ref) {
            auto* ref = refOf(it->ref);
            auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
            if (actor && dead(actor)) gone = true;
            else if (ref && ref->Get3D()) {
                it->pos = ref->data.location;
                it->pos.z += actor ? 130.f : 40.f;
            }
        }
        if (gone) {
            it = g_marks.erase(it);
            continue;
        }
        if (it->area == 0 || ourArea == 0 || it->area == ourArea) {
            Shown s;
            s.owner = it->owner;
            s.kind = it->kind;
            s.pos = it->pos;
            s.label = it->label;
            const auto d = it->pos - player->data.location;
            s.meters = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) / kUnitsPerMeter;
            s.left = 1.f - age / life;
            shown.push_back(std::move(s));
        }
        ++it;
    }
    std::scoped_lock lock(g_mtx);
    g_shown = std::move(shown);
    g_eye = player->data.location;
    g_yaw = player->data.angle.z;
    g_hidden = false;
}

void draw(const CoopStatus& st, float scale) {
    if (!g_on) return;
    if (st.mode != CoopStatus::Mode::Hosting && st.mode != CoopStatus::Mode::InSession) return;
    std::vector<Shown> shown;
    RE::NiPoint3 eye;
    float yaw = 0.f;
    {
        std::scoped_lock lock(g_mtx);
        if (g_hidden || g_shown.empty()) return;
        shown = g_shown;
        eye = g_eye;
        yaw = g_yaw;
    }
    auto* menus = RE::UI::GetSingleton();
    if (!menus || menus->GetMenuOpen("LoadingMenu") || menus->GetMenuOpen("PipboyMenu") || menus->GetMenuOpen("PauseMenu") ||
        menus->GetMenuOpen("MainMenu"))
        return;
    auto* cam = RE::Main::WorldRootCamera();
    if (!cam) return;
    float m[4][4];
    std::memcpy(m, cam->worldToCam, sizeof(m));
    const RE::NiRect<float> port = cam->port;

    const auto& io = ImGui::GetIO();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    auto* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float textSize = font->FontSize * io.FontGlobalScale * 0.9f;
    const float edgeX = 60.f * scale, edgeY = 60.f * scale;

    for (const auto& s : shown) {
        // Fades out over its last fifth.
        const float alpha = std::clamp(s.left * 5.f, 0.f, 1.f);
        if (alpha <= 0.01f) continue;
        float x = 0.f, y = 0.f, z = 0.f;
        bool onScreen = RE::NiCamera::WorldPtToScreenPt3(m, port, s.pos, x, y, z, 1e-5f) && z >= 0.f;
        float sx = 0.f, sy = 0.f;
        if (onScreen) {
            const float pw = port.right - port.left, ph = port.top - port.bottom;
            const float nx = std::abs(pw) > 1e-4f ? (x - port.left) / pw : x;
            const float ny = std::abs(ph) > 1e-4f ? (y - port.bottom) / ph : y;
            sx = nx * W;
            sy = (1.f - ny) * H;
            onScreen = sx >= edgeX && sx <= W - edgeX && sy >= edgeY && sy <= H - edgeY;
        }
        if (!onScreen) {
            // At the edge of the screen in its direction: ahead is up, behind is down.
            const float bearing = std::atan2(s.pos.x - eye.x, s.pos.y - eye.y) - yaw;
            sx = W * 0.5f + std::sin(bearing) * (W * 0.5f - edgeX);
            sy = H * 0.5f - std::cos(bearing) * (H * 0.5f - edgeY);
        }

        const bool enemy = s.kind == PingKind::Enemy;
        const ImU32 col = withAlpha(enemy ? IM_COL32(235, 70, 50, 255) : ui::theme::hud(1.f), alpha);
        const ImU32 dark = IM_COL32(0, 0, 0, static_cast<int>(170 * alpha));
        const float r = (onScreen ? 9.f : 7.f) * scale;
        const ImVec2 top{sx, sy - r}, right{sx + r, sy}, bottom{sx, sy + r}, left{sx - r, sy};
        dl->AddQuadFilled(ImVec2(top.x, top.y - 2.f), ImVec2(right.x + 2.f, right.y), ImVec2(bottom.x, bottom.y + 2.f),
                          ImVec2(left.x - 2.f, left.y), dark);
        if (onScreen) dl->AddQuadFilled(top, right, bottom, left, col);
        else dl->AddQuad(top, right, bottom, left, col, 2.f * scale);

        std::string who;
        for (const auto& member : st.party)
            if (member.id == s.owner) who = member.isLocal ? "You" : member.name;
        std::string line = s.label.empty() ? who : (who.empty() ? s.label : who + ": " + s.label);
        if (!line.empty()) line += "  ";
        line += std::format("{:.0f} m", s.meters);
        const ImVec2 ts = font->CalcTextSizeA(textSize, FLT_MAX, 0.f, line.c_str());
        const float tx = std::clamp(sx - ts.x * 0.5f, 4.f, W - ts.x - 4.f);
        textShadowed(dl, font, textSize, ImVec2(std::round(tx), std::round(sy + r + 3.f * scale)), col, alpha, line.c_str());
    }
}

void clear() {
    g_marks.clear();
    g_we = kNoPlayer;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_shown.clear();
    g_hidden = true;
}

}  // namespace wp::plugin::pings
