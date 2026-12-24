#include "throwables.h"
#include "allies.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <numbers>
#include <string>
#include <unordered_map>
#include <vector>

#include "crash_log.h"
#include "party_hits.h"
#include "puppets.h"
#include "rtti_peek.h"
#include "shots.h"

namespace wp::plugin::throwables {
namespace {

using clock = std::chrono::steady_clock;
constexpr float kDegrees = 180.f / std::numbers::pi_v<float>;
constexpr int   kMotionKeyframed = 2;

std::atomic<bool> g_on{true}, g_defuse{true};

// ---- what the projectile hooks saw (any thread) ----
struct Launch {
    std::uint32_t ref = 0, projectile = 0, weapon = 0, explosion = 0;
};
std::mutex                 g_hookMtx;
std::vector<Launch>        g_launched;  // ours, under g_hookMtx
std::vector<std::uint32_t> g_strays;    // stand-ins' own, under g_hookMtx

// ---- our own throws (game thread) ----
struct Own {
    std::uint16_t     number = 0;
    Launch            what;
    RE::ObjectRefHandle handle;
    Vec3              pos, angle, vel;
    bool              seen = false;      // found in the world at least once
    bool              resting = false;
    clock::time_point at{}, stillSince{}, restToldAt{}, bornAt{};
    int               carried = -1;      // how many of the item we carried on the last frame
};
std::vector<Own> g_own;
std::uint16_t    g_nextNumber = 1;

// ---- what the session thread sends ----
std::mutex          g_outMtx;
std::vector<Thrown> g_events;                             // must arrive, in order; under g_outMtx
std::unordered_map<std::uint16_t, Thrown> g_flying;       // newest place of each in flight; under g_outMtx

// ---- other players' throws shown here (game thread) ----
struct Copy {
    std::uint32_t     ref = 0;
    std::uint32_t     weapon = 0;
    bool              held = false;      // out of our own physics, nobody can pick it up
    bool              resting = false;
    clock::time_point heardAt{}, calledAt{}, madeAt{};
};
std::unordered_map<std::uint32_t, Copy> g_copies;         // key: player << 16 | number
struct Leaving {
    std::uint32_t     ref = 0;
    clock::time_point at{};
};
std::vector<Leaving> g_leaving;  // copies whose explosion was just set off: removed a moment later

// ---- numbers for the log ----
std::atomic<std::uint64_t> g_thrown{0}, g_blown{0}, g_pickedUp{0}, g_lost{0}, g_straysRemoved{0}, g_copiesMade{0},
    g_copiesFailed{0}, g_blasts{0}, g_blastsNative{0}, g_blastsNoRecord{0}, g_moves{0}, g_ignoredElsewhere{0};
int               g_logs = 0;
clock::time_point g_summaryAt{};

std::uint32_t keyOf(PlayerId player, std::uint16_t number) { return (static_cast<std::uint32_t>(player) << 16) | number; }

std::string nameOf(std::uint32_t formId) {
    if (!formId) return "none";
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

RE::TESObjectREFR* refOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? ref : nullptr;
}

float dist(const Vec3& a, const Vec3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

// How many of an item our character carries; -1 when the game function isn't known.
int countOf(RE::PlayerCharacter* player, std::uint32_t item) {
    static const bool known = [] {
        const auto id = RE::ID::TESObjectREFR::GetInventoryObjectCount;
        return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
    }();
    if (!known || !player) return -1;
    auto* form = RE::TESForm::GetFormByID(item);
    auto* object = form ? form->As<RE::TESBoundObject>() : nullptr;
    return object ? static_cast<int>(player->GetInventoryObjectCount(object)) : -1;
}

// The explosion a projectile record goes off with, 0 = none.
std::uint32_t explosionOf(std::uint32_t projectile) {
    auto* form = projectile ? RE::TESForm::GetFormByID(projectile) : nullptr;
    auto* record = form ? form->As<RE::BGSProjectile>() : nullptr;
    return record && record->data.explosionType ? record->data.explosionType->GetFormID() : 0u;
}

void tell(const Own& o, ThrowPhase phase) {
    Thrown t;
    t.number = o.number;
    t.phase = phase;
    t.weapon = o.what.weapon;
    t.projectile = o.what.projectile;
    t.explosion = o.what.explosion;
    t.pos = o.pos;
    t.angle = o.angle;
    t.vel = phase == ThrowPhase::Flying ? o.vel : Vec3{};
    std::scoped_lock lock(g_outMtx);
    if (phase == ThrowPhase::Flying) {
        g_flying[o.number] = t;
    } else {
        g_flying.erase(o.number);
        if (g_events.size() < 256) g_events.push_back(t);
    }
}

// How one of our own throws ended. The game takes a grenade out of the world when it goes
// off, and also when we pick a mine up again or walk so far away that its cell is put
// away; only the first is an explosion.
void ended(Own& o, RE::PlayerCharacter* player, clock::time_point now) {
    const auto here = player->GetPosition();
    const float away = dist(o.pos, Vec3{here.x, here.y, here.z});
    const int   carried = o.what.weapon ? countOf(player, o.what.weapon) : -1;
    ThrowPhase  phase = ThrowPhase::Exploded;
    const char* why = "it went off";
    if (!o.seen) {
        phase = ThrowPhase::Gone;
        why = "the game never put it into the world";
    } else if (o.resting && o.carried >= 0 && carried > o.carried) {
        phase = ThrowPhase::Gone;
        why = "we picked it up again";
        ++g_pickedUp;
    } else if (away > 6000.f) {
        phase = ThrowPhase::Gone;
        why = "we are far away from it; its part of the world was put away";
        ++g_lost;
    }
    if (phase == ThrowPhase::Exploded) {
        ++g_blown;
        // What it does to the enemies around it in the next seconds is our own attack
        // (a guest's hits are sent to the host only while it is attacking: npcs.h).
        shots::noteOwnAttack();
        // A signal for help that only our own game sets off (a vertibird to ride).
        if (o.what.weapon) allies::ownCallWentOff(o.what.weapon);
    }
    tell(o, phase);
    LOG_I(Sync, "throws: our {} (throw {}) ended {:.1f} s after it left the hand at ({:.0f}, {:.0f}, {:.0f}), {:.0f} m from "
                "us: {}; the others are told{}",
          nameOf(o.what.weapon ? o.what.weapon : o.what.projectile), o.number,
          std::chrono::duration<float>(now - o.bornAt).count(), o.pos.x, o.pos.y, o.pos.z, away / 70.f, why,
          phase == ThrowPhase::Exploded ? " to set off the same explosion there" : " to take their copy away");
}

void followOwn(clock::time_point now) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    std::vector<Launch> launched;
    {
        std::scoped_lock lock(g_hookMtx);
        launched.swap(g_launched);
    }
    for (const auto& l : launched) {
        if (std::any_of(g_own.begin(), g_own.end(), [&](const Own& o) { return o.what.ref == l.ref; })) continue;
        if (g_own.size() >= 64) break;  // a field of mines: the oldest are still followed
        Own o;
        o.number = g_nextNumber++;
        if (!g_nextNumber) g_nextNumber = 1;
        o.what = l;
        // The hook reads it off the grenade itself; if the game had not filled it in yet,
        // the record says which it is.
        if (!o.what.explosion) o.what.explosion = explosionOf(l.projectile);
        o.bornAt = o.at = o.stillSince = now;
        ++g_thrown;
        LOG_I(Sync, "throws: our own character threw {} (projectile {}, explosion {}); it is {:08X} here, throw {} for the "
                    "others",
              nameOf(l.weapon), nameOf(l.projectile), nameOf(o.what.explosion), l.ref, o.number);
        g_own.push_back(o);
    }
    for (auto it = g_own.begin(); it != g_own.end();) {
        auto& o = *it;
        RE::TESObjectREFR* ref = nullptr;
        RE::NiPointer<RE::TESObjectREFR> keep;
        if (!o.seen) {
            ref = refOf(o.what.ref);
            if (ref) o.handle = ref->GetHandle();
        } else {
            keep = o.handle.get();
            ref = keep.get();
            // The game uses the same id again for the next thing it makes.
            if (ref && (ref->GetFormID() != o.what.ref || ref->IsDeleted())) ref = nullptr;
        }
        const bool there = ref && !ref->IsDisabled() && ref->parentCell;
        if (!there) {
            // A moment to show up after the hook saw it; after that, gone is gone.
            if (!o.seen && now - o.bornAt < std::chrono::milliseconds(500)) {
                ++it;
                continue;
            }
            ended(o, player, now);
            it = g_own.erase(it);
            continue;
        }
        const auto p = ref->GetPosition();
        const Vec3 pos{p.x, p.y, p.z};
        const float dt = std::chrono::duration<float>(now - o.at).count();
        if (o.seen && dt > 0.001f) {
            const Vec3 v{(pos.x - o.pos.x) / dt, (pos.y - o.pos.y) / dt, (pos.z - o.pos.z) / dt};
            // Smoothed a little: one frame's step is a rough speed.
            o.vel = {o.vel.x * 0.5f + v.x * 0.5f, o.vel.y * 0.5f + v.y * 0.5f, o.vel.z * 0.5f + v.z * 0.5f};
        }
        const bool moved = !o.seen || dist(pos, o.pos) > 0.5f;
        o.seen = true;
        o.pos = pos;
        o.angle = {ref->data.angle.x, ref->data.angle.y, ref->data.angle.z};
        o.at = now;
        if (o.what.weapon) o.carried = countOf(player, o.what.weapon);
        if (moved) o.stillSince = now;
        const bool still = now - o.stillSince > std::chrono::milliseconds(400);
        if (!still) {
            if (o.resting) LOG_D(Sync, "throws: our throw {} moves again", o.number);
            o.resting = false;
            tell(o, ThrowPhase::Flying);
        } else if (!o.resting || now - o.restToldAt > std::chrono::seconds(2)) {
            // Said again every two seconds: who joins or walks up later sees the mine too.
            if (!o.resting)
                LOG_D(Sync, "throws: our throw {} ({}) lies at ({:.0f}, {:.0f}, {:.0f}) now", o.number, nameOf(o.what.weapon),
                      pos.x, pos.y, pos.z);
            o.resting = true;
            o.restToldAt = now;
            o.vel = {};
            tell(o, ThrowPhase::Resting);
        }
        ++it;
    }
}

// The grenades our game launched for stand-ins: out of the world. (Their explosion was
// already taken off them in the hook, so one that is not removed in time fizzles.)
void removeStrays() {
    std::vector<std::uint32_t> strays;
    {
        std::scoped_lock lock(g_hookMtx);
        strays.swap(g_strays);
    }
    for (const auto id : strays) {
        auto* ref = refOf(id);
        if (!ref) continue;
        const auto p = ref->GetPosition();
        const bool a = scriptEnable(ref, false);
        const bool b = scriptDelete(ref);
        ++g_straysRemoved;
        if (g_logs < 200) {
            ++g_logs;
            LOG_I(Sync, "throws: a stand-in's game-made grenade {:08X} at ({:.0f}, {:.0f}, {:.0f}) is taken out of our game "
                        "({}); its player's own throw is the one shown",
                  id, p.x, p.y, p.z, a && b ? "calls sent" : "a call was REFUSED");
        }
    }
}

void removeCopy(Copy& c) {
    if (auto* ref = refOf(c.ref)) {
        scriptEnable(ref, false);
        scriptDelete(ref);
    }
    c.ref = 0;
}

// Is the thrower in the same part of the world as we are? Their stand-in only stands in
// our game then; the same numbers in another building are another place.
bool sharesArea(PlayerId player) {
    for (const auto& [owner, actor] : Puppets::get().bodies())
        if (owner == player && actor) return true;
    return false;
}

void sweep(clock::time_point now) {
    for (auto it = g_leaving.begin(); it != g_leaving.end();) {
        if (now - it->at < std::chrono::milliseconds(250)) {
            ++it;
            continue;
        }
        if (auto* ref = refOf(it->ref)) {
            scriptEnable(ref, false);
            scriptDelete(ref);
        }
        it = g_leaving.erase(it);
    }
    for (auto it = g_copies.begin(); it != g_copies.end();) {
        auto& c = it->second;
        // Its thrower went quiet (left, crashed, walked into another area): a grenade is
        // told many times a second, a lying mine every two seconds.
        const auto quiet = now - c.heardAt;
        if (quiet > (c.resting ? std::chrono::seconds(12) : std::chrono::seconds(6))) {
            LOG_D(Sync, "throws: nothing heard of player {}'s throw {} for {:.0f} s; our copy {:08X} is taken away",
                  it->first >> 16, it->first & 0xFFFF, std::chrono::duration<float>(quiet).count(), c.ref);
            removeCopy(c);
            it = g_copies.erase(it);
            continue;
        }
        ++it;
    }
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncThrows;
    g_defuse = s.syncThrows && s.standinGrenadeDefuse;
    static bool said = false;
    if (!said) {
        said = true;
        LOG_I(Sync, "throws: sync_throws {}; a stand-in's own grenade {} (standin_grenade_defuse = {})",
              s.syncThrows ? "1: the thrower's game flies a grenade, every other game shows it and sets off the same explosion"
                           : "0: every game throws for itself",
              g_defuse ? "loses its explosion and is removed" : "is left alone", s.standinGrenadeDefuse ? 1 : 0);
    }
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }
bool defuse() { return g_defuse.load(std::memory_order_relaxed); }

void ownLaunched(std::uint32_t ref, std::uint32_t projectile, std::uint32_t weapon, std::uint32_t explosion) {
    if (!enabled() || !ref) return;
    std::scoped_lock lock(g_hookMtx);
    if (g_launched.size() < 64) g_launched.push_back({ref, projectile, weapon, explosion});
}

void standInLaunched(std::uint32_t ref) {
    if (!enabled() || !ref) return;
    std::scoped_lock lock(g_hookMtx);
    if (g_strays.size() < 64 && std::find(g_strays.begin(), g_strays.end(), ref) == g_strays.end()) g_strays.push_back(ref);
}

void onFrame() {
    if (!enabled()) return;
    const auto now = clock::now();
    removeStrays();
    followOwn(now);
    sweep(now);
    if (now - g_summaryAt > std::chrono::seconds(30)) {
        g_summaryAt = now;
        if (g_thrown.load() || g_copiesMade.load() || g_straysRemoved.load())
            for (const auto& line : debugLines()) LOG_D(Sync, "{}", line);
    }
}

std::vector<Thrown> take() {
    std::vector<Thrown> out;
    std::scoped_lock lock(g_outMtx);
    // Where each is now first, then how any ended: an end is never followed by a place.
    for (const auto& [number, t] : g_flying) out.push_back(t);
    g_flying.clear();
    out.insert(out.end(), g_events.begin(), g_events.end());
    g_events.clear();
    return out;
}

void apply(const Thrown& t) {
    if (!enabled() || !t.number || t.player == kNoPlayer) return;
    const auto now = clock::now();
    const auto key = keyOf(t.player, t.number);
    auto       it = g_copies.find(key);
    if (!sharesArea(t.player)) {
        // Thrown somewhere we are not: nothing to show. A copy from before they left goes.
        if (it != g_copies.end()) {
            removeCopy(it->second);
            g_copies.erase(it);
        }
        if (t.phase != ThrowPhase::Flying && g_ignoredElsewhere++ < 20)
            LOG_D(Sync, "throws: player {}'s throw {} is in another part of the world; not shown here",
                  static_cast<int>(t.player), t.number);
        return;
    }
    // A signal that calls help (allies.h) goes off in one game only: the host's for a flare
    // or artillery smoke (its game runs who comes), the caller's own for a vertibird. A
    // signal gun's shot is no thrown thing either: no copy of the gun flies through the air.
    if (allies::isCall(t.weapon)) {
        const bool gun = allies::isCallGun(t.weapon);
        if (t.phase == ThrowPhase::Exploded) {
            if (it != g_copies.end()) {
                g_leaving.push_back({it->second.ref, now});
                g_copies.erase(it);
            }
            const auto explosion = t.explosion ? t.explosion : explosionOf(t.projectile);
            auto* form = explosion ? RE::TESForm::GetFormByID(explosion) : nullptr;
            if (!allies::setOffHere(t.weapon)) {
                LOG_I(Sync, "throws: player {}'s signal {} (throw {}) went off at ({:.0f}, {:.0f}, {:.0f}); not set off in our "
                            "game: {}",
                      static_cast<int>(t.player), nameOf(t.weapon), t.number, t.pos.x, t.pos.y, t.pos.z,
                      allies::hostRuns(t.weapon) ? "the host's game sets it off and runs who comes"
                                                 : "only the caller's own game sets it off (it is their ride)");
            } else if (form && form->Is(RE::ENUM_FORM_ID::kEXPL)) {
                const auto blast = placeObjectAt(explosion, RE::NiPoint3(t.pos.x, t.pos.y, t.pos.z), RE::NiPoint3());
                ++g_blasts;
                if (blast) ++g_blastsNative;
                LOG_I(Sync, "throws: player {}'s signal {} (throw {}) went off at ({:.0f}, {:.0f}, {:.0f}); we host, so its "
                            "explosion {} is set off there in our game and who it calls comes here: {}",
                      static_cast<int>(t.player), nameOf(t.weapon), t.number, t.pos.x, t.pos.y, t.pos.z, nameOf(explosion),
                      blast ? std::format("made by the engine as {:08X}", blast) : std::string("the engine made NOTHING"));
            } else {
                ++g_blastsNoRecord;
                LOG_W(Sync, "throws: player {}'s signal {} (throw {}) went off, but its explosion {:08X} is not a record of our "
                            "game; nobody is called",
                      static_cast<int>(t.player), nameOf(t.weapon), t.number, explosion);
            }
            return;
        }
        if (gun) return;  // in flight or gone: nothing to show
    }
    if (t.phase == ThrowPhase::Gone) {
        if (it == g_copies.end()) return;
        LOG_I(Sync, "throws: player {}'s {} (throw {}) is gone without going off; our copy {:08X} is taken away",
              static_cast<int>(t.player), nameOf(t.weapon), t.number, it->second.ref);
        removeCopy(it->second);
        g_copies.erase(it);
        return;
    }
    // A copy to show it by, made the first time we hear of the throw. An explosion needs
    // one too: it is set off from the copy's place.
    if (it == g_copies.end() || !refOf(it->second.ref)) {
        if (g_copies.size() >= 128 && it == g_copies.end()) return;
        const auto made = t.weapon ? placeObjectAt(t.weapon, RE::NiPoint3(t.pos.x, t.pos.y, t.pos.z),
                                                   RE::NiPoint3(t.angle.x, t.angle.y, t.angle.z))
                                   : 0u;
        if (!made) {
            if (g_copiesFailed++ < 10)
                LOG_W(Sync, "throws: no copy could be made of player {}'s {} (throw {}); it is not shown here",
                      static_cast<int>(t.player), nameOf(t.weapon), t.number);
            return;
        }
        ++g_copiesMade;
        Copy c;
        c.ref = made;
        c.weapon = t.weapon;
        c.madeAt = now;
        it = g_copies.insert_or_assign(key, c).first;
        LOG_I(Sync, "throws: player {} threw {} (throw {}): our copy {:08X} is put at ({:.0f}, {:.0f}, {:.0f})",
              static_cast<int>(t.player), nameOf(t.weapon), t.number, made, t.pos.x, t.pos.y, t.pos.z);
    }
    auto& c = it->second;
    auto* ref = refOf(c.ref);
    if (!ref) return;
    c.heardAt = now;
    // Out of our own physics, and not to be picked up: it is its thrower's grenade. The
    // game takes these calls only once the copy has a shape, a few frames after it is made.
    if (!c.held && ref->Get3D()) {
        c.held = true;
        scriptSetMotionType(ref, kMotionKeyframed);
        scriptBlockActivation(ref, true, true);
    }
    if (t.phase == ThrowPhase::Exploded) {
        scriptStopTranslation(ref);
        scriptSetPosition(ref, t.pos.x, t.pos.y, t.pos.z);
        const auto explosion = t.explosion ? t.explosion : explosionOf(t.projectile);
        auto* form = explosion ? RE::TESForm::GetFormByID(explosion) : nullptr;
        if (form && form->Is(RE::ENUM_FORM_ID::kEXPL)) {
            // For show on a guest: what it takes off anyone's health in our game is given
            // back. On the host it is given back to the party only: what it does to enemies
            // counts (party_hits.h).
            party_hits::noteBlast(t.pos.x, t.pos.y, t.pos.z);
            // Made straight through the engine, like the copy itself. Dec 22 test: the
            // script call PlaceAtMe was sent for both of the friend's grenades and the host
            // saw and heard nothing, and nothing near lost any health to it: the script
            // engine refuses that call for every record that isn't an actor (puppets.cpp,
            // placeObjectAt). The script call is only tried if the engine makes nothing.
            const auto blast = placeObjectAt(explosion, RE::NiPoint3(t.pos.x, t.pos.y, t.pos.z), RE::NiPoint3());
            const bool sent = blast || scriptPlaceAtMe(ref, explosion);
            const auto how = blast ? std::format("made by the engine as {:08X}", blast)
                                   : std::string(sent ? "the engine made NOTHING; script call sent" : "NOTHING made, call REFUSED");
            if (blast) ++g_blastsNative;
            ++g_blasts;
            LOG_I(Sync, "throws: player {}'s {} (throw {}) went off at ({:.0f}, {:.0f}, {:.0f}); the same explosion {} is set "
                        "off there in our game ({}); {}",
                  static_cast<int>(t.player), nameOf(t.weapon), t.number, t.pos.x, t.pos.y, t.pos.z, nameOf(explosion), how,
                  party_hits::blastCounts() ? "we host: what it does to enemies counts, the party is not hurt by it"
                                            : "for show: the host's game says what it hurt");
        } else {
            ++g_blastsNoRecord;
            LOG_W(Sync, "throws: player {}'s {} (throw {}) went off, but its explosion {:08X} is not a record of our game; "
                        "nothing to show",
                  static_cast<int>(t.player), nameOf(t.weapon), t.number, explosion);
        }
        // The copy goes a moment later, after the calls above have run.
        g_leaving.push_back({c.ref, now});
        g_copies.erase(it);
        return;
    }
    if (t.phase == ThrowPhase::Resting) {
        if (!c.resting || now - c.calledAt > std::chrono::seconds(5)) {
            scriptStopTranslation(ref);
            scriptSetPosition(ref, t.pos.x, t.pos.y, t.pos.z);
            scriptSetAngle(ref, t.angle.x * kDegrees, t.angle.y * kDegrees, t.angle.z * kDegrees);
            c.calledAt = now;
            if (!c.resting)
                LOG_D(Sync, "throws: player {}'s throw {} lies at ({:.0f}, {:.0f}, {:.0f}); our copy {:08X} is set there",
                      static_cast<int>(t.player), t.number, t.pos.x, t.pos.y, t.pos.z, c.ref);
        }
        c.resting = true;
        return;
    }
    // In flight: glided to where it will be a moment from now, at the speed that gets it
    // there, so one glide runs into the next (the way loose objects are moved: objects.cpp).
    c.resting = false;
    if (now - c.calledAt < std::chrono::milliseconds(30) || !ref->Get3D()) return;
    constexpr float kLead = 0.15f;  // seconds ahead
    const Vec3 aim{t.pos.x + t.vel.x * kLead, t.pos.y + t.vel.y * kLead, t.pos.z + t.vel.z * kLead};
    const auto here = ref->Get3D()->world.translate;
    const float gap = dist(aim, Vec3{here.x, here.y, here.z});
    if (gap > 3000.f) {
        scriptStopTranslation(ref);
        scriptSetPosition(ref, t.pos.x, t.pos.y, t.pos.z);  // too far to glide: put there
    } else {
        scriptTranslateTo(ref, aim.x, aim.y, aim.z, t.angle.x * kDegrees, t.angle.y * kDegrees, t.angle.z * kDegrees,
                          std::clamp(gap / kLead, 20.f, 8000.f));
    }
    c.calledAt = now;
    ++g_moves;
}

bool isCopy(std::uint32_t ref) {
    if (!ref) return false;
    for (const auto& [key, c] : g_copies)
        if (c.ref == ref) return true;
    for (const auto& l : g_leaving)
        if (l.ref == ref) return true;
    return false;
}

void clear() {
    for (auto& [key, c] : g_copies) removeCopy(c);
    g_copies.clear();
    for (const auto& l : g_leaving)
        if (auto* ref = refOf(l.ref)) {
            scriptEnable(ref, false);
            scriptDelete(ref);
        }
    g_leaving.clear();
    g_own.clear();
    {
        std::scoped_lock lock(g_outMtx);
        g_events.clear();
        g_flying.clear();
    }
    std::scoped_lock lock(g_hookMtx);
    g_launched.clear();
}

std::vector<std::string> debugLines() {
    return {std::format("throws: our own {} thrown ({} went off, {} picked up again, {} left behind); stand-ins' game-made "
                        "grenades removed {}; others' throws: {} copies made ({} failed), {} glides, {} explosions set off "
                        "({} made by the engine, {} with no record here), {} given back in health by the blast guard, {} kept (we host)",
                        g_thrown.load(), g_blown.load(), g_pickedUp.load(), g_lost.load(), g_straysRemoved.load(),
                        g_copiesMade.load(), g_copiesFailed.load(), g_moves.load(), g_blasts.load(), g_blastsNative.load(), g_blastsNoRecord.load(),
                        party_hits::blastGivenBack(), party_hits::blastKept())};
}

}  // namespace wp::plugin::throwables
