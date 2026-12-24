#include "party_hits.h"

#include <algorithm>
#include "diag.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "rtti_peek.h"
#include "scaling.h"
#include "xp.h"

namespace wp::plugin::party_hits {
namespace {

constexpr std::size_t kHandleHealthDamage = 0x110;  // Actor::HandleHealthDamage(Actor* attacker, float damage)

using health_t = void (*)(RE::Actor*, RE::Actor*, float);

std::atomic<bool>                         g_on{false};
std::atomic<bool>                         g_friendlyFire{false};
// Explosions set off for show (noteBlast). Read in the hook on whatever thread the game
// deals damage on.
struct Blast {
    float        x = 0, y = 0, z = 0;
    std::int64_t untilMs = 0;
    bool         counts = false;  // we host: what it takes off anyone outside the party stays off
    float        range = 1750.f;  // units around it (25 m unless said otherwise)
};
std::atomic<bool>          g_weHost{false};
std::atomic<std::uint64_t> g_blastKept{0}, g_blastKills{0};
std::mutex                 g_blastMtx;
std::array<Blast, 8>       g_blastList{};          // under g_blastMtx
std::atomic<std::int64_t>  g_blastUntilMs{0};      // the latest end of any: no lock taken when none is live
std::atomic<std::uint64_t> g_blastGiven{0};
constexpr float            kBlastRange = 1750.f;   // 25 m
constexpr std::int64_t     kBlastMs = 1500;

thread_local int           t_realDamage = 0;       // RealDamage alive on this thread

struct Dying {
    std::atomic<std::uint32_t> id{0};
    std::atomic<std::int64_t>  untilMs{0};
};
std::array<Dying, 16>      g_dying{};
std::atomic<unsigned>      g_dyingNext{0};

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 0 = in none, 1 = in one that is for show, 2 = in one whose damage counts here.
int inBlast(RE::Actor* a, bool dyingToo = false) {
    const auto now = nowMs();
    if (now >= g_blastUntilMs.load(std::memory_order_relaxed)) return 0;
    const auto id = a->GetFormID();
    for (const auto& d : g_dying)
        if (!dyingToo && d.id.load(std::memory_order_relaxed) == id && now < d.untilMs.load(std::memory_order_relaxed))
            return 0;
    const auto p = a->GetPosition();
    std::scoped_lock lock(g_blastMtx);
    for (const auto& b : g_blastList) {
        if (now >= b.untilMs) continue;
        const float dx = p.x - b.x, dy = p.y - b.y, dz = p.z - b.z;
        if (dx * dx + dy * dy + dz * dz < b.range * b.range) return b.counts ? 2 : 1;
    }
    return 0;
}
std::atomic<health_t>                     g_origActor{nullptr}, g_origPlayer{nullptr};
std::array<std::atomic<std::uint32_t>, 8> g_standInIds{};
std::atomic<std::uint64_t>                g_given{0};    // party-on-party hits given back
std::atomic<std::uint64_t>                g_watched{0};  // hits on party members by anyone

// What the hook saw, logged on the game thread.
struct Seen {
    std::uint32_t victim = 0, attacker = 0;
    float         damage = 0, before = 0, after = 0;
    bool          party = false;  // attacker was one of the party: given back
    bool          kept = false;   // lost to another player's grenade on the host: it counts
    bool          blast = false;  // lost to an explosion set off for show: given back
    int           scaled = 0;     // enemy scaling: 1 = part of our hit given back, 2 = an enemy's hit made harder
};
std::mutex        g_mtx;
std::vector<Seen> g_seen;  // under g_mtx
int               g_logged = 0, g_blastLogged = 0;

bool isOwn(const RE::Actor* a) {
    return a && a == RE::PlayerCharacter::GetSingleton();
}

bool isStandIn(std::uint32_t id) {
    if (!id) return false;
    for (const auto& s : g_standInIds)
        if (s.load(std::memory_order_relaxed) == id) return true;
    return false;
}

bool isParty(const RE::Actor* a) {
    return a && (isOwn(a) || isStandIn(a->GetFormID()));
}

float health(RE::Actor* a) {
    auto* avs = RE::ActorValue::GetSingleton();
    return avs && avs->health ? a->GetActorValue(*avs->health) : 0.f;
}

void keep(const Seen& s) {
    std::scoped_lock lock(g_mtx);
    if (g_seen.size() < 128) g_seen.push_back(s);
}

// Enemy scaling (scaling.h), "more enemy health": the health is already off when the hook
// runs, so part of what one of the party took off someone outside it is given back before
// the game reacts to the loss (a hit that would have killed leaves the enemy standing).
void scaleHealth(RE::Actor* self, float damage) {
    const float amount = std::fabs(damage);
    const auto life = static_cast<unsigned>(self->lifeState);
    if (!(amount > 0.f) || life == 1u || life == 2u) return;  // dying or dead already
    const auto p = self->GetPosition();
    const float kept = scaling::keptShareAt(p.x, p.y, p.z);
    if (!(kept < 0.999f) || !(kept > 0.f)) return;
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    const float given = amount * (1.f - kept);
    const float before = health(self);
    self->RestoreActorValue(*avs->health, given);
    scaling::noteHealthScaled(given);
    Seen s;
    s.victim = self->GetFormID();
    s.damage = amount;
    s.before = before;
    s.after = health(self);
    s.scaled = 1;
    keep(s);
}

// "More enemy damage" (host only): a hit by someone outside the party on our character or
// on a stand-in takes a little more off. What a stand-in loses is sent to its player.
void scaleDamage(RE::Actor* self, RE::Actor* attacker, float damage) {
    const float amount = std::fabs(damage);
    if (!(amount > 0.f)) return;
    const auto p = self->GetPosition();
    const float factor = scaling::damageFactorAt(p.x, p.y, p.z);
    if (!(factor > 1.001f)) return;
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    const float added = amount * (factor - 1.f);
    const float before = health(self);
    {
        const RealDamage real;  // ours: never given back, never scaled again
        self->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -added);
    }
    scaling::noteDamageScaled(added);
    Seen s;
    s.victim = self->GetFormID();
    s.attacker = attacker->GetFormID();
    s.damage = amount;
    s.before = before;
    s.after = health(self);
    s.scaled = 2;
    keep(s);
}

void handle(RE::Actor* self, RE::Actor* attacker, float damage, const std::atomic<health_t>& orig) {
    const auto call = orig.load();
    // Enemy scaling with the party's size. Never for health the mod itself takes off
    // (another game's word for a hit is scaled where that hit was worked out).
    if (self && t_realDamage == 0) {
        if (!isParty(self)) {
            if (isOwn(attacker)) scaleHealth(self, damage);
        } else if (attacker && attacker != self && !isParty(attacker)) {
            scaleDamage(self, attacker, damage);
        }
    }
    // Another player's grenade going off in our game is for show (throwables.h): what it
    // takes off anyone is given back, and the game's reaction to the loss is skipped.
    // (Our own character's hits are never part of it: we may be shooting at the same enemy.)
    if (self && t_realDamage == 0 && (!attacker || isStandIn(attacker->GetFormID())) &&
        !(g_friendlyFire.load(std::memory_order_relaxed) && isOwn(self))) {
        if (const int blast = inBlast(self)) {
            Seen s;
            s.victim = self->GetFormID();
            s.attacker = attacker ? attacker->GetFormID() : 0;
            s.damage = damage;
            s.before = health(self);
            // On the host, what the grenade does to anyone outside the party is the real thing:
            // the host's game has the last word on every enemy's health anyway, and it works
            // the blast out for itself. Dec 22 test (second): the thrower's own game took
            // nothing off a Bloodbug 0.8 m from his grenade, the host's copy of the blast took
            // 148 off it and gave it back, so the grenade did nothing for anybody.
            if (blast == 2 && !isParty(self)) {
                // Killed by it: the party's kill, said before the game lets it die.
                if (s.before <= 0.f) {
                    xp::notePartyKill(s.victim, "a guest's grenade");
                    g_blastKills.fetch_add(1, std::memory_order_relaxed);
                }
                scaleHealth(self, damage);  // enemy scaling: the thrower's hit, worked out here
                if (call) call(self, attacker, damage);
                s.kept = true;
                s.after = health(self);
                g_blastKept.fetch_add(1, std::memory_order_relaxed);
                keep(s);
                return;
            }
            auto* avs = RE::ActorValue::GetSingleton();
            if (avs && avs->health) self->RestoreActorValue(*avs->health, std::fabs(damage));
            s.blast = true;
            s.after = health(self);
            g_blastGiven.fetch_add(1, std::memory_order_relaxed);
            keep(s);
            return;
        }
    }
    // Only a party member being hurt is looked at; every other actor goes straight through.
    if (!g_on.load(std::memory_order_relaxed) || !self || !isParty(self)) {
        if (call) call(self, attacker, damage);
        return;
    }
    Seen s;
    s.victim = self->GetFormID();
    s.attacker = attacker ? attacker->GetFormID() : 0;
    s.damage = damage;
    s.before = health(self);
    g_watched.fetch_add(1, std::memory_order_relaxed);
    if (attacker && attacker != self && isParty(attacker)) {
        // One of us hurt one of us: give the health back and skip the game's reaction to it
        // (an NPC's answer to being hit is what made the stand-in punch back).
        auto* avs = RE::ActorValue::GetSingleton();
        if (avs && avs->health) self->RestoreActorValue(*avs->health, std::fabs(damage));
        s.party = true;
        s.after = health(self);
        g_given.fetch_add(1, std::memory_order_relaxed);
        keep(s);
        return;
    }
    if (call) call(self, attacker, damage);
    s.after = health(self);
    keep(s);
}

void actorThunk(RE::Actor* self, RE::Actor* attacker, float damage) {
    handle(self, attacker, damage, g_origActor);
}
void playerThunk(RE::Actor* self, RE::Actor* attacker, float damage) {
    handle(self, attacker, damage, g_origPlayer);
}

// Patches one table's slot after asking the game's type information what the table is.
bool hook(REL::ID id, const char* rttiName, std::atomic<health_t>& orig, health_t thunk) {
    const auto base = rtti::imageBase();
    const REL::Relocation<std::uintptr_t> where{id};
    const auto address = where.address();
    char cls[96] = "?";
    std::uint32_t offset = 0xFFFFFFFFu;
    const bool named = rtti::inGameImage(address) && rtti::className(address, cls, sizeof(cls), &offset);
    if (!named || std::strcmp(cls, rttiName) != 0 || offset != 0) {
        LOG_W(Sync, "party hits: {} not guarded: its table at +{:X} reads as class '{}' offset {}", rttiName,
              address - base, named ? cls : "unreadable", offset);
        return false;
    }
    auto* vtbl = reinterpret_cast<std::uintptr_t*>(address);
    const auto was = vtbl[kHandleHealthDamage];
    if (!rtti::inGameImage(was)) {
        LOG_W(Sync, "party hits: {} not guarded: its health-damage slot doesn't point into the game", rttiName);
        return false;
    }
    orig = reinterpret_cast<health_t>(was);
    const auto mine = reinterpret_cast<std::uintptr_t>(thunk);
    const bool ok = REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kHandleHealthDamage]), &mine, sizeof(mine));
    LOG_I(Sync, "party hits: {} health damage {} (table +{:X}, slot was +{:X})", rttiName,
          ok ? "guarded" : "COULD NOT BE HOOKED", address - base, was - base);
    return ok;
}

std::string name(std::uint32_t id) {
    if (!id) return "nobody";
    if (id == 0x14) return "OUR CHARACTER";
    if (isStandIn(id)) return std::format("stand-in {:08X}", id);
    auto* form = RE::TESForm::GetFormByID(id);
    const auto n = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return n.empty() ? std::format("{:08X}", id) : std::format("{:08X} '{}'", id, n);
}

}  // namespace

void install(const Settings& s) {
    static bool done = false;
    if (done) return;
    done = true;
    const bool guard = !s.friendlyFire && s.partyHitsGuard;
    g_friendlyFire = s.friendlyFire;
    // The hook is also what makes another player's grenade harmless in our game (sync_throws).
    // And what scales enemies with the party's size (scaling.h): a host can ask that of us
    // whatever our own INI says, so the hook is always put in.
    const bool a = hook(RE::VTABLE::Actor[0], ".?AVActor@@", g_origActor, &actorThunk);
    const bool p = hook(RE::VTABLE::PlayerCharacter[0], ".?AVPlayerCharacter@@", g_origPlayer, &playerThunk);
    g_on = guard && (a || p);
    LOG_I(Sync, "party hits: {}; a hit one player does to another is {} (stand-ins {}, our character {}); another player's "
                "grenade going off here is {}",
          a || p ? "on" : "OFF (nothing hooked)", guard ? "given back" : "let through (friendly_fire 1 or party_hits_guard 0)",
          a ? "guarded" : "NOT guarded", p ? "guarded" : "NOT guarded",
          s.syncThrows ? "for show: the health it takes is given back" : "not shown (sync_throws 0)");
}

void noteBlast(float x, float y, float z) {
    const auto now = nowMs();
    std::scoped_lock lock(g_blastMtx);
    auto* slot = &g_blastList[0];
    for (auto& b : g_blastList)
        if (b.untilMs < slot->untilMs) slot = &b;  // the one that ended longest ago
    *slot = {x, y, z, now + kBlastMs, g_weHost.load(std::memory_order_relaxed), kBlastRange};
    g_blastUntilMs.store(std::max(g_blastUntilMs.load(std::memory_order_relaxed), now + kBlastMs), std::memory_order_relaxed);
}

void noteShowBlast(float x, float y, float z, float meters) {
    const auto now = nowMs();
    constexpr std::int64_t kShowMs = 800;
    std::scoped_lock lock(g_blastMtx);
    auto* slot = &g_blastList[0];
    for (auto& b : g_blastList)
        if (b.untilMs < slot->untilMs) slot = &b;
    *slot = {x, y, z, now + kShowMs, false, std::clamp(meters, 1.f, 25.f) * 70.f};
    g_blastUntilMs.store(std::max(g_blastUntilMs.load(std::memory_order_relaxed), now + kShowMs), std::memory_order_relaxed);
}

void noteDying(std::uint32_t formId) {
    if (!formId) return;
    auto& d = g_dying[g_dyingNext.fetch_add(1, std::memory_order_relaxed) % g_dying.size()];
    d.untilMs.store(nowMs() + 3000, std::memory_order_relaxed);
    d.id.store(formId, std::memory_order_relaxed);
}

RealDamage::RealDamage() { ++t_realDamage; }
RealDamage::~RealDamage() { --t_realDamage; }

void setHost(bool weHost) { g_weHost.store(weHost, std::memory_order_relaxed); }
bool blastCounts() { return g_weHost.load(std::memory_order_relaxed); }
bool inCountingBlast(RE::Actor* actor) { return actor && inBlast(actor, true) == 2; }
std::uint64_t blastKept() { return g_blastKept.load(std::memory_order_relaxed); }

std::uint64_t blastGivenBack() { return g_blastGiven.load(std::memory_order_relaxed); }

void setStandIns(const std::vector<RE::Actor*>& actors) {
    std::size_t i = 0;
    for (auto* a : actors)
        if (a && i < g_standInIds.size()) g_standInIds[i++].store(a->GetFormID(), std::memory_order_relaxed);
    for (; i < g_standInIds.size(); ++i) g_standInIds[i].store(0, std::memory_order_relaxed);
}

bool isPartyId(std::uint32_t formId) {
    return formId == 0x14 || isStandIn(formId);
}

void onFrame() {
    std::vector<Seen> seen;
    {
        std::scoped_lock lock(g_mtx);
        if (g_seen.empty()) return;
        seen.swap(g_seen);
    }
    for (const auto& s : seen) {
        if (s.scaled) {
            static int scaledLogged = 0;
            if (scaledLogged++ >= 80) continue;
            if (s.scaled == 1)
                LOG_D(Sync, "scaling: {} lost {:.1f} health to one of the party; players are near, so part is given back "
                            "(health {:.0f} -> {:.0f})",
                      name(s.victim), s.damage, s.before, s.after);
            else
                LOG_D(Sync, "scaling: {} hit {} for {:.1f}; players are near, so it does more (health {:.0f} -> {:.0f})",
                      name(s.attacker), name(s.victim), s.damage, s.before, s.after);
            continue;
        }
        if (s.kept) {
            if (g_blastLogged++ < 80)
                LOG_I(Sync, "party hits: {} lost {:.1f} health to another player's grenade going off here; we host, so it "
                            "counts (health now {:.0f}{}; {} such so far, {} kills)",
                      name(s.victim), std::fabs(s.damage), s.after, s.before <= 0.f ? ", it dies: the party's kill" : "",
                      g_blastKept.load(), g_blastKills.load());
            continue;
        }
        // Party-on-party hits always (they are rare and are the point); others, the first 60.
        if (s.blast) {
            if (g_blastLogged++ < 80)
                LOG_I(Sync, "party hits: {} lost {:.1f} health to another player's grenade going off here (from {}); given "
                            "back, its thrower's game says what it did (health {:.0f} -> {:.0f}; {} such so far)",
                      name(s.victim), std::fabs(s.damage), name(s.attacker), s.before, s.after, g_blastGiven.load());
            continue;
        }
        if (!s.party && g_logged >= 60) continue;
        if (g_logged < 400) ++g_logged;
        else if (s.party && g_given.load() % 20 != 0) continue;
        if (s.party)
            LOG_I(Sync, "party hits: {} hit {} for {:.1f}; given back, the game's reaction skipped (health {:.0f} -> {:.0f}; "
                        "{} such hits so far)",
                  name(s.attacker), name(s.victim), s.damage, s.before, s.after, g_given.load());
        else
            LOG_D(Sync, "party hits: {} hit {} for {:.1f} (health {:.0f} when the hook ran, {:.0f} after the game's handling)",
                  name(s.attacker), name(s.victim), s.damage, s.before, s.after);
    }
}

}  // namespace wp::plugin::party_hits
