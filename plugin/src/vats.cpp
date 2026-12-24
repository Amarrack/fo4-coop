#include "vats.h"
#include "fx.h"

#include <chrono>
#include <format>
#include <string>
#include <vector>

#include "coop_service.h"
#include "crash_log.h"
#include "diag.h"

namespace wp::plugin::vats {
namespace {

using clock = std::chrono::steady_clock;
using Type = RE::Setting::SETTING_TYPE;

struct Override {
    std::string   name;
    float         value = 0.f;
    RE::Setting*  setting = nullptr;  // found when the session started
    float         before = 0.f;       // put back when the session ends
    bool          applied = false;
};

bool                  g_enabled = true;
bool                  g_timeGuard = true;
bool                  g_probe = true;
bool                  g_noCinematic = true;
std::vector<Override> g_overrides;
bool                  g_lastRunning = false;
bool                  g_wasOpen = false;
clock::time_point     g_openedAt{};
clock::time_point     g_nextProbe{};
std::uint32_t         g_guardFixes = 0;     // times the time guard put the clock back to 1 this opening
float                 g_lowestMult = 1.f;   // lowest time multiplier seen this opening
// The view we were in before VATS (first or third person), and how often this playback the
// game's cinematic camera was taken off again.
RE::CameraState       g_viewBefore = RE::CameraState::kFirstPerson;
std::uint32_t         g_cameraFixes = 0;
constexpr std::uint32_t kMaxCameraFixes = 40;

bool inSession() { return g_enabled && CoopService::get().running(); }

// A game setting ("fVATSTimeMultTargetSelect") or, failing that, an INI setting
// ("fVATSEnterSec:VATS").
RE::Setting* findSetting(const std::string& name) {
    if (auto* gmst = RE::GameSettingCollection::GetSingleton())
        if (auto* s = gmst->GetSetting(name)) return s;
    return RE::GetINISetting(name);
}

bool numeric(Type t) {
    return t == Type::kFloat || t == Type::kInt || t == Type::kUInt || t == Type::kBinary;
}

float readNumber(const RE::Setting* s) {
    switch (s->GetType()) {
        case Type::kFloat: return s->GetFloat();
        case Type::kInt: return static_cast<float>(s->GetInt());
        case Type::kUInt: return static_cast<float>(s->GetUInt());
        case Type::kBinary: return s->GetBinary() ? 1.f : 0.f;
        default: return 0.f;
    }
}

void writeNumber(RE::Setting* s, float v) {
    switch (s->GetType()) {
        case Type::kFloat: s->SetFloat(v); break;
        case Type::kInt: s->SetInt(static_cast<std::int32_t>(v)); break;
        case Type::kUInt: s->SetUInt(static_cast<std::uint32_t>(v < 0.f ? 0.f : v)); break;
        case Type::kBinary: s->SetBinary(v != 0.f); break;
        default: break;
    }
}

void applySettings() {
    for (auto& o : g_overrides) {
        o.setting = findSetting(o.name);
        if (!o.setting) {
            LOG_W(Core, "vats: game setting {} not found, left alone", o.name);
            continue;
        }
        if (!numeric(o.setting->GetType())) {
            LOG_W(Core, "vats: game setting {} is not a number, left alone", o.name);
            o.setting = nullptr;
            continue;
        }
        const float was = readNumber(o.setting);
        o.before = was;
        writeNumber(o.setting, o.value);
        o.applied = true;
        LOG_I(Core, "vats: {} {} -> {} for the session", o.name, was, readNumber(o.setting));
    }
}

void restoreSettings() {
    for (auto& o : g_overrides) {
        if (!o.applied || !o.setting) continue;
        writeNumber(o.setting, o.before);
        o.applied = false;
        LOG_I(Core, "vats: {} back to {} (session over)", o.name, readNumber(o.setting));
    }
}

// The game's clock and VATS are read through the Address Library; ids it doesn't have
// turn the guard and the probe off instead of reading a wrong address.
bool timerKnown() {
    static const bool ok = [] {
        const bool k = crash_log::knowsId(RE::ID::BSTimer::Singleton.id()) &&
                       crash_log::knowsId(RE::ID::BSTimer::QGlobalTimeMultiplier.id()) &&
                       crash_log::knowsId(RE::ID::BSTimer::SetGlobalTimeMultiplier.id());
        if (!k) LOG_W(Core, "vats: the Address Library has no game clock ids, the time guard is off");
        return k;
    }();
    return ok;
}

RE::VATS* vatsSingleton() {
    static const bool ok = [] {
        const bool k = crash_log::knowsId(RE::ID::VATS::Singleton.id());
        if (!k) LOG_W(Core, "vats: the Address Library has no VATS id, playback is not watched");
        return k;
    }();
    return ok ? RE::VATS::GetSingleton() : nullptr;
}

RE::PlayerCamera* playerCamera() {
    static const bool ok = [] {
        const bool k = crash_log::knowsId(RE::ID::PlayerCamera::Singleton.id()) &&
                       crash_log::knowsId(RE::ID::PlayerCamera::SetState.id());
        if (!k) LOG_W(Core, "vats: the Address Library has no player camera ids, the cinematic camera stays");
        return k;
    }();
    return ok ? RE::PlayerCamera::GetSingleton() : nullptr;
}

std::uint32_t cameraStateId() {
    auto* cam = playerCamera();
    auto* cur = cam ? cam->currentState.get() : nullptr;
    return cur ? static_cast<std::uint32_t>(cur->id.get()) : 99u;
}

// While VATS plays our shots the game cuts to its cinematic camera (and the kill cam). In a
// session the view stays our own: whenever the camera is in its VATS state during
// playback, it is put back to the view we had before VATS. The shots themselves still play
// (VATS aims and fires them); only the camera is ours.
void keepOwnView(bool playing, bool open) {
    auto* cam = playerCamera();
    auto* cur = cam ? cam->currentState.get() : nullptr;
    if (!cur) return;
    const auto id = cur->id.get();
    if (!open) {
        if (id == RE::CameraState::kFirstPerson || id == RE::CameraState::k3rdPerson) g_viewBefore = id;
        return;
    }
    if (!playing || id != RE::CameraState::kVATS) return;
    if (g_cameraFixes >= kMaxCameraFixes) return;
    auto* back = cam->cameraStates[g_viewBefore].get();
    if (!back || back == cur) return;
    cam->SetState(back);
    ++g_cameraFixes;
    if (g_cameraFixes == 1)
        LOG_I(Core, "vats: shots are playing; the cinematic camera was taken off, the view is our own again ({})",
              g_viewBefore == RE::CameraState::kFirstPerson ? "first person" : "third person");
    else if (g_cameraFixes == kMaxCameraFixes)
        LOG_W(Core, "vats: the game put its cinematic camera back {} times in one playback; left alone until VATS closes "
                    "(vats_no_cinematic = 0 turns this off)",
              kMaxCameraFixes);
}

float actionPoints(RE::PlayerCharacter* player) {
    auto* avs = RE::ActorValue::GetSingleton();
    return avs && avs->actionPoints && player ? player->GetActorValue(*avs->actionPoints) : -1.f;
}

void probe(const char* what, RE::VATS* v) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    const float mult = timerKnown() ? RE::BSTimer::QGlobalTimeMultiplier() : -1.f;
    const float target = timerKnown() ? RE::BSTimer::QGlobalTimeMultiplierTarget() : -1.f;
    std::uint32_t mode = 0, commands = 0, kills = 0, targetId = 0;
    float slow = -1.f, playerSlow = -1.f, playback = -1.f;
    if (v) {
        mode = v->mode.underlying();
        commands = static_cast<std::uint32_t>(v->commands.size());
        kills = static_cast<std::uint32_t>(v->killCount);
        slow = v->magicTimeSlowdown;
        playerSlow = v->playerMagicTimeSlowdown;
        playback = v->VATSPlaybackTimer;
        if (auto* t = v->VATSTarget.get()) targetId = t->GetFormID();
    }
    LOG_I(Core,
          "vats: {}: time x{:.2f} (target x{:.2f}), mode {}, {} queued, kills {}, slowdown {:.2f}/{:.2f}, "
          "playback timer {:.2f}, target {:08X}, AP {:.0f}, critical meter {:.2f} ({} ready), clock put back {} times "
          "(lowest x{:.2f}), camera state {} (own view put back {} times)",
          what, mult, target, mode, commands, kills, slow, playerSlow, playback, targetId, actionPoints(player),
          player ? player->vatsCriticalCharge : -1.f, player ? player->vatsCriticalCount : 0u, g_guardFixes,
          g_lowestMult, cameraStateId(), g_cameraFixes);
}

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.vatsRealtime;
    g_timeGuard = s.vatsTimeGuard;
    g_probe = s.vatsProbe;
    g_noCinematic = s.vatsNoCinematic;
    g_overrides.clear();
    for (const auto& item : s.vatsSettings) {
        const auto eq = item.find('=');
        if (eq == std::string::npos) {
            LOG_W(Core, "vats: vats_settings entry '{}' has no '=', skipped", item);
            continue;
        }
        Override o;
        o.name = item.substr(0, eq);
        while (!o.name.empty() && o.name.back() == ' ') o.name.pop_back();
        try {
            o.value = std::stof(item.substr(eq + 1));
        } catch (...) {
            LOG_W(Core, "vats: vats_settings entry '{}' has no number, skipped", item);
            continue;
        }
        g_overrides.push_back(std::move(o));
    }
    LOG_I(Core, "vats: real-time VATS in sessions {} ({} game settings, time guard {}, probe {}, own view while shots play {})",
          g_enabled ? "on" : "off (vats_realtime = 0)", g_overrides.size(), g_timeGuard ? 1 : 0, g_probe ? 1 : 0,
          g_noCinematic ? 1 : 0);
}

void onFrame() {
    const bool running = inSession();
    if (running != g_lastRunning) {
        g_lastRunning = running;
        if (running) applySettings();
        else restoreSettings();
    }
    if (!running) {
        g_wasOpen = false;
        return;
    }
    auto* ui = RE::UI::GetSingleton();
    auto* v = vatsSingleton();
    const bool menuOpen = ui && ui->GetMenuOpen("VATSMenu");
    const bool playing = v && v->mode.underlying() != 0;
    const bool open = menuOpen || playing;
    const auto now = clock::now();

    if (open && !g_wasOpen) {
        g_openedAt = now;
        g_nextProbe = now + std::chrono::seconds(1);
        g_guardFixes = 0;
        g_cameraFixes = 0;
        g_lowestMult = 1.f;
        if (g_probe) probe("opened", v);
    } else if (!open && g_wasOpen) {
        if (g_probe) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - g_openedAt).count();
            probe(std::format("closed after {:.1f} s", ms / 1000.0).c_str(), v);
        }
    }
    g_wasOpen = open;
    if (g_noCinematic) keepOwnView(playing, open);
    if (!open) return;

    if (timerKnown()) {
        const float mult = RE::BSTimer::QGlobalTimeMultiplier();
        if (mult < g_lowestMult) g_lowestMult = mult;
        // Time a chem slowed for the whole party (fx.h) stays slowed in VATS too.
        const float want = fx::partySlow();
        if (g_timeGuard && mult < want - 0.01f) {
            if (auto* timer = RE::BSTimer::GetSingleton()) {
                timer->SetGlobalTimeMultiplier(want, true);
                if (g_guardFixes == 0)
                    LOG_I(Core, "vats: the world was slowed to x{:.2f} ({}), put back to x{:.2f}", mult,
                          playing ? "shots playing" : "picking targets", want);
                ++g_guardFixes;
            }
        }
    }
    if (g_probe && now >= g_nextProbe) {
        g_nextProbe = now + std::chrono::seconds(1);
        probe(playing ? "playing shots" : "picking targets", v);
    }
}

void magicSlowdown(float& world, float& player) {
    world = player = -1.f;
    if (auto* v = vatsSingleton()) {
        world = v->magicTimeSlowdown;
        player = v->playerMagicTimeSlowdown;
    }
}

}  // namespace wp::plugin::vats
