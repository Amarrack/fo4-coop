#include "fx.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "crash_log.h"
#include "load_watch.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"
#include "vats.h"

namespace wp::plugin::fx {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kLightUp = 95.f;       // units above the stand-in's feet (chest height)
constexpr float kLightAhead = 20.f;    // units in front of it, so its own body doesn't swallow the light
constexpr float kSweepMeters = 150.f;  // how far around us left-over lights are looked for

std::atomic<bool>          g_light{true}, g_chems{true}, g_slow{false};  // g_slow: slowed time is shared (chem_slow_time and sync_slow_time)
std::atomic<bool>          g_noSlow{true};                              // chem_slow_time = 0: no chem slows time in a session
std::atomic<std::uint32_t> g_lightForm{0x0001ED2D};  // defaultPipboyLight
std::atomic<bool>          g_installed{false}, g_active{false};
std::atomic<bool>          g_canLight{false}, g_canTime{false};

// Our own state, for the session thread.
std::mutex g_mtx;  // g_own, g_ownDirty, g_debug
PlayerFx   g_own;
bool       g_ownDirty = false;
std::vector<std::string> g_debug;

// Game thread only.
struct Other {
    PlayerFx      fx;
    RE::Actor*    body = nullptr;          // the stand-in the chems below were given to
    std::set<std::uint32_t> given;         // chems that body took
    std::uint32_t lightRef = 0;            // the light we placed for it, 0 = none
    clock::time_point lightTryAt{};
    int           lightTries = 0;
    bool          lightLogged = false;
};
std::map<PlayerId, Other> g_others;
clock::time_point g_readAt{}, g_sweepAt{}, g_debugAt{};
bool              g_haveOwn = false;       // the first reading was taken (and told)
float             g_imposed = 1.f;         // the speed we last put our game at for the party; 1 = none
float             g_ownSlow = 1.f;
float             g_ownEffect = 1.f;       // the speed a slow-time effect on our own character asks for; 1 = none
bool              g_holding = false;       // we are keeping the clock at x1 against such an effect
std::uint64_t     g_holds = 0;
std::uint64_t     g_lightsPlaced = 0, g_lightsRemoved = 0, g_chemsGiven = 0, g_chemsRefused = 0, g_timeSets = 0,
                  g_strays = 0;
int               g_logs = 0;

std::string nameOf(std::uint32_t form) {
    auto* f = RE::TESForm::GetFormByID(form);
    const auto name = f ? RE::TESFullName::GetFullName(*f) : std::string_view{};
    return name.empty() ? std::format("{:08X}", form) : std::format("{:08X} '{}'", form, name);
}

std::string listOf(const std::vector<std::uint32_t>& chems) {
    if (chems.empty()) return "none";
    std::string out;
    for (const auto c : chems) out += (out.empty() ? "" : ", ") + nameOf(c);
    return out;
}

bool isSlowTime(const RE::EffectSetting* setting) {
    return setting && static_cast<std::int32_t>(setting->data.archetype.underlying()) ==
                          static_cast<std::int32_t>(RE::EffectArchetypes::ArchetypeID::kSlowTime);
}

bool slowsTime(const RE::MagicItem* item) {
    if (!item) return false;
    for (const auto* e : item->listOfEffects)
        if (e && isSlowTime(e->effectSetting))
            return true;
    return false;
}

// What our own character shows right now.
PlayerFx readOwn(RE::PlayerCharacter* player) {
    PlayerFx fx;
    if (g_light && g_canLight) fx.light = player->IsPipboyLightOn();
    std::set<std::uint32_t> chems;
    if (auto* list = player->GetActiveEffectList()) {
        constexpr auto kGone = static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kInactive) |
                               static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kDispelled);
        for (const auto& held : list->data) {
            const auto* e = held.get();
            if (!e || !e->spell || (static_cast<std::uint32_t>(e->flags.underlying()) & kGone)) continue;
            const auto* setting = e->effect ? e->effect->effectSetting : nullptr;
            if (isSlowTime(setting) &&
                e->magnitude > 0.f && e->magnitude < 1.f)
                fx.slow = std::min(fx.slow, std::max(e->magnitude, kMinSlow));
            if (g_chems && e->spell->Is(RE::ENUM_FORM_ID::kALCH) && e->spell->GetFormID() < 0xFF000000u)
                chems.insert(e->spell->GetFormID());
        }
    }
    for (const auto c : chems) {
        if (fx.chems.size() >= kMaxFxChems) break;
        fx.chems.push_back(c);
    }
    return fx;
}

void removeLight(Other& o, const char* why) {
    if (!o.lightRef) return;
    auto* form = RE::TESForm::GetFormByID(o.lightRef);
    if (auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr) {
        scriptEnable(ref, false);
        scriptDelete(ref);
        ++g_lightsRemoved;
    }
    if (g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "fx: player {}'s light {:08X} taken away ({})", static_cast<int>(o.fx.player), o.lightRef, why);
    }
    o.lightRef = 0;
    o.lightLogged = false;
}

RE::NiPoint3 lightSpot(RE::Actor* body) {
    auto p = body->GetPosition();
    const float yaw = body->data.angle.z;
    p.x += std::sin(yaw) * kLightAhead;
    p.y += std::cos(yaw) * kLightAhead;
    p.z += kLightUp;
    return p;
}

// Keeps player `o`'s light at its stand-in, placing it first when there is none yet.
void carryLight(Other& o, RE::Actor* body, clock::time_point now) {
    const auto spot = lightSpot(body);
    if (!o.lightRef) {
        if (o.lightTries >= 5 || now < o.lightTryAt) return;
        ++o.lightTries;
        o.lightTryAt = now + std::chrono::seconds(2);
        o.lightRef = placeObjectAt(g_lightForm.load(), spot, RE::NiPoint3{});
        if (o.lightRef) ++g_lightsPlaced;
        if (g_logs < 400) {
            ++g_logs;
            if (o.lightRef)
                LOG_I(Sync, "fx: player {} has its light on; light {:08X} (record {:08X}) placed at its stand-in", static_cast<int>(o.fx.player),
                      o.lightRef, g_lightForm.load());
            else
                LOG_W(Sync, "fx: player {} has its light on, but no light of record {:08X} could be placed (try {} of 5)",
                      static_cast<int>(o.fx.player), g_lightForm.load(), o.lightTries);
        }
        return;
    }
    auto* form = RE::TESForm::GetFormByID(o.lightRef);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted()) {
        o.lightRef = 0;  // the game dropped it (a loading screen): placed again
        return;
    }
    // Another area than the stand-in's (it walked through a door): a new one is placed there.
    if (ref->parentCell && body->parentCell && ref->parentCell != body->parentCell &&
        (ref->parentCell->IsInterior() || body->parentCell->IsInterior())) {
        removeLight(o, "its stand-in is in another area");
        return;
    }
    ref->data.location.x = spot.x;
    ref->data.location.y = spot.y;
    ref->data.location.z = spot.z;
    ref->Update3DPosition(true);
    if (auto* node = ref->Get3D()) {
        node->local.translate = spot;
        if (!o.lightLogged) {
            o.lightLogged = true;
            LOG_I(Sync, "fx: player {}'s light {:08X} is in the world and follows its stand-in", static_cast<int>(o.fx.player), o.lightRef);
        }
    }
}

// The stand-in takes what its player took.
void giveChems(Other& o, RE::Actor* body) {
    if (o.body != body) {
        // Another body (it was placed again after a loading screen): it has taken nothing yet.
        o.body = body;
        o.given.clear();
    }
    for (const auto c : o.fx.chems) {
        if (o.given.count(c)) continue;
        o.given.insert(c);
        auto* form = RE::TESForm::GetFormByID(c);
        const auto* item = form ? form->As<RE::AlchemyItem>() : nullptr;
        const char* skip = !item ? "no such chem in our game" : slowsTime(item) ? "it slows time, which the party shares another way"
                                   : item->hostileCount > 0 ? "it does harm, which would be passed on to its player" : nullptr;
        bool sent = false;
        if (!skip) {
            sent = scriptUseItem(body, c);
            if (sent) ++g_chemsGiven;
            else ++g_chemsRefused;
        }
        if (g_logs < 400) {
            ++g_logs;
            if (skip) LOG_I(Sync, "fx: player {} took {}; its stand-in doesn't ({})", static_cast<int>(o.fx.player), nameOf(c), skip);
            else
                LOG_I(Sync, "fx: player {} took {}; its stand-in takes one too: {}", static_cast<int>(o.fx.player), nameOf(c),
                      sent ? "call sent" : "call REFUSED");
        }
    }
    // What has worn off there may be taken again later.
    std::erase_if(o.given, [&](std::uint32_t c) { return std::find(o.fx.chems.begin(), o.fx.chems.end(), c) == o.fx.chems.end(); });
}

// chem_slow_time = 0: a chem on our own character must not slow our game.
void holdTime() {
    if (!g_canTime) return;
    auto* timer = RE::BSTimer::GetSingleton();
    if (!timer) return;
    if (g_ownEffect > 0.995f) {
        if (g_holding) {
            g_holding = false;
            LOG_I(Sync, "fx: the slow-time chem on our character is over; the clock was put back to x1 {} times while it ran", g_holds);
        }
        return;
    }
    const float mult = RE::BSTimer::QGlobalTimeMultiplier();
    if (!g_holding) {
        g_holding = true;
        g_holds = 0;
        float world = -1.f, mine = -1.f;
        vats::magicSlowdown(world, mine);
        LOG_I(Sync, "fx: a chem on our character asks for time at x{:.2f}; in a session time is not slowed (chem_slow_time = 0): "
                    "the clock (now x{:.2f}; the game's own slow-time numbers: world {:.2f}, player {:.2f}) is held at x1",
              g_ownEffect, mult, world, mine);
    }
    if (mult < 0.99f) {
        timer->SetGlobalTimeMultiplier(1.f, true);
        ++g_holds;
        ++g_timeSets;
    }
}

// Time is the party's: our game runs at the slowest speed any other player's chem set.
void shareTime() {
    if (g_noSlow) {
        holdTime();
        return;
    }
    float want = 1.f;
    PlayerId whose = kNoPlayer;
    if (g_slow)
        for (const auto& [id, o] : g_others)
            if (o.fx.slow < want) {
                want = o.fx.slow;
                whose = id;
            }
    if (!g_canTime) return;
    auto* timer = RE::BSTimer::GetSingleton();
    if (!timer) return;
    const float now = RE::BSTimer::QGlobalTimeMultiplier();
    if (want < 0.995f) {
        // Our own chem may slow us further: the game does that itself.
        const float target = std::min(want, g_ownSlow);
        if (g_imposed > 0.995f) {
            float world = -1.f, mine = -1.f;
            vats::magicSlowdown(world, mine);
            LOG_I(Sync, "fx: player {}'s chem slows time to x{:.2f}; our game runs at that speed too (it ran at x{:.2f}; the game's "
                        "own slow-time numbers here: world {:.2f}, player {:.2f})",
                  static_cast<int>(whose), want, now, world, mine);
        }
        g_imposed = target;
        if (now > target + 0.01f) {
            timer->SetGlobalTimeMultiplier(target, true);
            ++g_timeSets;
        }
    } else if (g_imposed < 0.995f) {
        // Over. Our own chem, if one is still running, keeps its own speed.
        const float back = g_ownSlow < 0.995f ? g_ownSlow : 1.f;
        timer->SetGlobalTimeMultiplier(back, true);
        LOG_I(Sync, "fx: the party's slowed time is over; our game is back at x{:.2f} (it ran at x{:.2f})", back, now);
        g_imposed = 1.f;
    }
}

// Lights of ours that a save made during a session kept: nobody carries them any more.
void sweep() {
    const auto form = g_lightForm.load();
    if (!form) return;
    for (const auto& r : objects::nearbyMadeOf(form, kSweepMeters)) {
        const auto id = r->GetFormID();
        bool ours = false;
        for (const auto& [pid, o] : g_others) ours = ours || o.lightRef == id;
        if (ours) continue;
        scriptEnable(r.get(), false);
        scriptDelete(r.get());
        ++g_strays;
        LOG_I(Sync, "fx: light {:08X} is left over from an earlier session (nobody carries it); removed", id);
    }
}

void refreshDebug() {
    std::vector<std::string> lines;
    std::string others;
    for (const auto& [id, o] : g_others)
        others += std::format(" [player {}: light {}{}, slow x{:.2f}, chems {}]", static_cast<int>(id), o.fx.light ? "on" : "off",
                              o.lightRef ? std::format(" ({:08X})", o.lightRef) : std::string(), o.fx.slow, o.fx.chems.size());
    lines.push_back(std::format("fx: sync_light {}, sync_chems {}, slow time {}; ours: light {}, slow x{:.2f}, chems {}; "
                                "others:{}",
                                g_light.load(), g_chems.load(), g_noSlow.load() ? "off" : g_slow.load() ? "shared" : "own", g_own.light ? "on" : "off", g_ownSlow, g_own.chems.size(),
                                others.empty() ? " none" : others));
    lines.push_back(std::format("fx: lights placed {}, removed {}, left-overs removed {}; chems given to stand-ins {}, refused {}; "
                                "time set {} times, party speed now x{:.2f}",
                                g_lightsPlaced, g_lightsRemoved, g_strays, g_chemsGiven, g_chemsRefused, g_timeSets, g_imposed));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_light = s.syncLight;
    g_chems = s.syncChems;
    g_noSlow = !s.chemSlowTime;
    g_slow = s.chemSlowTime && s.syncSlowTime;
    g_lightForm = s.lightForm;
}

void install() {
    if (g_installed.exchange(true)) return;
    const auto known = [](const auto& id) { return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address()); };
    g_canLight = known(RE::ID::PlayerCharacter::IsPipboyLightOn);
    g_canTime = crash_log::knowsId(RE::ID::BSTimer::Singleton.id()) && crash_log::knowsId(RE::ID::BSTimer::QGlobalTimeMultiplier.id()) &&
                crash_log::knowsId(RE::ID::BSTimer::SetGlobalTimeMultiplier.id());
    auto* light = RE::TESForm::GetFormByID(g_lightForm.load());
    LOG_I(Sync, "fx: light {} (sync_light = {}, our own light can{} be read, stand-ins get record {:08X}{}); chems {} (sync_chems); "
                "a chem's slowed time: {} (chem_slow_time, sync_slow_time; the game clock can{} be set)",
          g_light.load() ? "shown" : "not shown", g_light.load(), g_canLight.load() ? "" : " NOT", g_lightForm.load(),
          light && light->Is(RE::ENUM_FORM_ID::kLIGH) ? "" : ", which is NOT a light in this game", g_chems.load() ? "shared" : "not shared",
          g_noSlow.load() ? "none in a session, the clock is held at x1" : g_slow.load() ? "shared by the party" : "the taker's game only",
          g_canTime.load() ? "" : " NOT");
}

std::optional<PlayerFx> take() {
    g_active = true;
    std::scoped_lock lock(g_mtx);
    if (!g_ownDirty) return std::nullopt;
    g_ownDirty = false;
    return g_own;
}

void apply(const PlayerFx& fx) {
    if (fx.player == kNoPlayer) return;
    auto& o = g_others[fx.player];
    const bool news = !(o.fx == fx);
    const bool lightWas = o.fx.light;
    o.fx = fx;
    if (!g_light) o.fx.light = false;
    if (!g_chems) o.fx.chems.clear();
    if (!g_slow) o.fx.slow = 1.f;
    if (lightWas != o.fx.light) {
        o.lightTries = 0;
        o.lightTryAt = {};
    }
    if (news && g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "fx: player {}: light {}, time x{:.2f}, chems at work: {}", static_cast<int>(fx.player), fx.light ? "on" : "off",
              fx.slow, listOf(fx.chems));
    }
}

void playerLeft(PlayerId id) {
    const auto it = g_others.find(id);
    if (it == g_others.end()) return;
    removeLight(it->second, "its player left");
    g_others.erase(it);
}

float partySlow() { return g_imposed; }

void onFrame() {
    if (!g_installed) return;
    const auto now = clock::now();
    if (!g_active) {
        // Outside a session only left-over lights matter.
        if (g_light && now - g_sweepAt >= std::chrono::seconds(15) && !load_watch::loading()) {
            g_sweepAt = now;
            sweep();
        }
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || load_watch::loading()) return;

    // Our own character, four times a second.
    if (now - g_readAt >= std::chrono::milliseconds(250)) {
        g_readAt = now;
        auto fx = readOwn(player);
        g_ownEffect = fx.slow;
        // What the others hear: only a slowdown that is shared.
        if (!g_slow) fx.slow = 1.f;
        g_ownSlow = g_noSlow ? 1.f : g_ownEffect;
        std::scoped_lock lock(g_mtx);
        if (!g_haveOwn || fx.light != g_own.light || fx.slow != g_own.slow || fx.chems != g_own.chems) {
            if (g_logs < 400) {
                ++g_logs;
                float world = -1.f, mine = -1.f;
                vats::magicSlowdown(world, mine);
                LOG_I(Sync, "fx: our character: light {}, time x{:.2f} (game clock x{:.2f}, the game's own slow-time numbers: world "
                            "{:.2f}, player {:.2f}), chems at work: {}; the others are told",
                      fx.light ? "on" : "off", fx.slow, g_canTime ? RE::BSTimer::QGlobalTimeMultiplier() : -1.f, world, mine,
                      listOf(fx.chems));
            }
            g_own = std::move(fx);
            g_ownDirty = true;
            g_haveOwn = true;
        }
    }

    // The others: light and chems on their stand-ins.
    const auto bodies = Puppets::get().bodies();
    for (auto& [id, o] : g_others) {
        RE::Actor* body = nullptr;
        for (const auto& [owner, actor] : bodies)
            if (owner == id) body = actor;
        if (!body) {
            removeLight(o, "its stand-in is not in our world");
            o.body = nullptr;
            o.given.clear();
            continue;
        }
        if (o.fx.light) carryLight(o, body, now);
        else removeLight(o, "its player switched it off");
        if (g_chems) giveChems(o, body);
    }
    shareTime();

    if (g_light && now - g_sweepAt >= std::chrono::seconds(15)) {
        g_sweepAt = now;
        sweep();
    }
    if (now - g_debugAt >= std::chrono::milliseconds(500)) {
        g_debugAt = now;
        refreshDebug();
    }
}

void clear() {
    g_active = false;
    for (auto& [id, o] : g_others) removeLight(o, "session over");
    g_others.clear();
    if (g_imposed < 0.995f && g_canTime) {
        if (auto* timer = RE::BSTimer::GetSingleton()) timer->SetGlobalTimeMultiplier(g_ownSlow < 0.995f ? g_ownSlow : 1.f, true);
        LOG_I(Sync, "fx: session over; the party's slowed time no longer holds our game back");
    }
    g_imposed = 1.f;
    g_ownEffect = 1.f;
    g_holding = false;
    g_haveOwn = false;
    std::scoped_lock lock(g_mtx);
    g_own = {};
    g_ownDirty = false;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::fx
