#include "party_hits.h"
#include "diag.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <vector>

#include "rtti_peek.h"

namespace wp::plugin::party_hits {
namespace {

constexpr std::size_t kHandleHealthDamage = 0x110;  // Actor::HandleHealthDamage(Actor* attacker, float damage)

using health_t = void (*)(RE::Actor*, RE::Actor*, float);

std::atomic<bool>                         g_on{false};
std::atomic<health_t>                     g_origActor{nullptr}, g_origPlayer{nullptr};
std::array<std::atomic<std::uint32_t>, 8> g_standInIds{};
std::atomic<std::uint64_t>                g_given{0};    // party-on-party hits given back
std::atomic<std::uint64_t>                g_watched{0};  // hits on party members by anyone

// What the hook saw, logged on the game thread.
struct Seen {
    std::uint32_t victim = 0, attacker = 0;
    float         damage = 0, before = 0, after = 0;
    bool          party = false;  // attacker was one of the party: given back
};
std::mutex        g_mtx;
std::vector<Seen> g_seen;  // under g_mtx
int               g_logged = 0;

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

void handle(RE::Actor* self, RE::Actor* attacker, float damage, const std::atomic<health_t>& orig) {
    const auto call = orig.load();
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
    if (s.friendlyFire || !s.partyHitsGuard) {
        LOG_I(Sync, "party hits: not guarded (friendly_fire {}, party_hits_guard {})", s.friendlyFire ? 1 : 0,
              s.partyHitsGuard ? 1 : 0);
        return;
    }
    const bool a = hook(RE::VTABLE::Actor[0], ".?AVActor@@", g_origActor, &actorThunk);
    const bool p = hook(RE::VTABLE::PlayerCharacter[0], ".?AVPlayerCharacter@@", g_origPlayer, &playerThunk);
    g_on = a || p;
    LOG_I(Sync, "party hits: {}; a hit one player does to another is given back (stand-ins {}, our character {})",
          g_on ? "on" : "OFF (nothing hooked)", a ? "guarded" : "NOT guarded", p ? "guarded" : "NOT guarded");
}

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
        // Party-on-party hits always (they are rare and are the point); others, the first 60.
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
