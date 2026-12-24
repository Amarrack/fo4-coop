#include "allies.h"
#include "diag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "containers.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "npcs.h"
#include "objects.h"
#include "overlay.h"
#include "puppets.h"
#include "session_role.h"

namespace wp::plugin::allies {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kEffectRange = 70.0f;    // meters around our character whose actors' effects are read
constexpr float kStandingRange = 90.0f;  // ... and whose essential/protected flags the host reads
constexpr float kUnits = 70.0f;          // game units in a meter
constexpr std::uint32_t kEssentialBit = 1u << 18, kProtectedBit = 1u << 19;  // Actor::BOOL_FLAGS
constexpr std::uint32_t kUniqueBit = 1u << 5;                               // ACTOR_BASE_DATA::Flag::kUnique

std::atomic<bool> g_effectsOn{true}, g_companionsOn{true}, g_standingOn{true}, g_callsOn{true};
std::atomic<bool> g_installed{false}, g_active{false}, g_weHost{false};
std::atomic<PlayerId> g_me{kNoPlayer};
std::atomic<int>  g_followKey{0x4B}, g_tradeKey{0x4C};
std::atomic<float> g_reach{4.0f};

// The signals, readable from the projectile hooks without a lock.
constexpr std::size_t kMaxCalls = 16;
std::array<std::atomic<std::uint32_t>, kMaxCalls> g_callGuns{}, g_callThrowsHost{}, g_callThrowsOwn{};
std::atomic<std::int64_t> g_ownCallUntilMs{0};

std::mutex               g_mtx;  // g_out, g_debug, g_kinds, g_spells
std::vector<AllyEvent>   g_out;
std::vector<std::string> g_debug;
std::vector<int>           g_kinds;   // effect archetypes that are told
std::vector<std::uint32_t> g_spells;  // spells that are told whatever their kind

// ---- game thread only ----
// Calmed and commanded creatures.
struct EffectKey {
    std::uint32_t actor = 0, spell = 0;  // OUR reference id, the spell's record
    bool          operator==(const EffectKey&) const = default;
};
struct EffectKeyHash {
    std::size_t operator()(const EffectKey& k) const { return (static_cast<std::size_t>(k.actor) << 32) ^ k.spell; }
};
struct OwnEffect {
    std::uint32_t     hostActor = 0, effect = 0;
    clock::time_point seenAt{};
};
std::unordered_map<EffectKey, OwnEffect, EffectKeyHash> g_ownEffects;
std::unordered_set<std::uint32_t> g_loggedOther;  // spells of ours on actors that are no news (logged once each)
struct Pending {
    std::uint32_t     actor = 0, spell = 0, caster = 0;
    PlayerId          player = kNoPlayer;
    clock::time_point at{};
};
std::vector<Pending> g_pending;  // others' spells put on our actors: looked at once more a moment later

// Who can't die. Host: what was told, by our reference id. Guest: the host's word by the
// host's id, and what our own copies were before we changed them (by our id).
std::unordered_map<std::uint32_t, std::uint8_t>  g_toldStanding, g_wantStanding;
std::unordered_map<std::uint32_t, std::uint32_t> g_wasBits;

// Companions. Host: who each follows. Everyone: what the host said.
struct Follow {
    PlayerId          player = kNoPlayer;
    clock::time_point pushAt{}, jumpAt{}, bodySeenAt{};
    bool              waitSent = false;
};
std::unordered_map<std::uint32_t, Follow>   g_follow;      // host: by our reference id
std::unordered_map<std::uint32_t, PlayerId> g_followSaid;  // by the host's id
struct OpenDue {
    std::uint32_t     actor = 0;  // OUR copy
    clock::time_point at{};
};
std::vector<OpenDue> g_openDue;
bool              g_followKeyWas = false, g_tradeKeyWas = false;
clock::time_point g_askedAt{};

clock::time_point g_effectsAt{}, g_standingAt{}, g_followAt{}, g_debugAt{}, g_pendingAt{};
std::uint64_t g_effectsTold = 0, g_effectsEnded = 0, g_effectsHeard = 0, g_effectsDone = 0, g_effectsMissed = 0,
              g_standingTold = 0, g_standingHeard = 0, g_standingSet = 0, g_followAsks = 0, g_followPushes = 0,
              g_tradeAsks = 0, g_tradeAnswers = 0, g_tradeFixes = 0;
std::atomic<std::uint64_t> g_callsDefused{0}, g_callsOwn{0};
int g_logs = 0;

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count();
}

bool inList(const std::array<std::atomic<std::uint32_t>, kMaxCalls>& list, std::uint32_t id) {
    if (!id) return false;
    for (const auto& e : list)
        if (e.load(std::memory_order_relaxed) == id) return true;
    return false;
}

void setList(std::array<std::atomic<std::uint32_t>, kMaxCalls>& list, const std::vector<std::uint32_t>& ids) {
    for (std::size_t i = 0; i < kMaxCalls; ++i) list[i].store(i < ids.size() ? ids[i] : 0u, std::memory_order_relaxed);
}

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return name.empty() ? "unnamed" : std::string(name);
}

std::string nameOfForm(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", id) : std::format("{:08X} '{}'", id, name);
}

std::string who(PlayerId p) {
    if (p == g_me.load()) return "you";
    return p == sessionHost() ? std::string("the host") : std::format("player {}", static_cast<int>(p) + 1);
}

void hud(const std::string& text) { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); }

bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

RE::Actor* loadedActor(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!actor || actor->IsDeleted() || actor->IsDisabled() || !actor->parentCell || !actor->Get3D()) return nullptr;
    return actor;
}

RE::Actor* bodyOf(PlayerId player) {
    for (const auto& [owner, actor] : Puppets::get().bodies())
        if (owner == player && actor) return actor;
    return nullptr;
}

float dist(const RE::NiPoint3& a, const RE::NiPoint3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

void tell(AllyEvent e) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 512) g_out.push_back(std::move(e));
}

std::uint32_t bitsOf(const RE::Actor* actor) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &actor->boolFlags, (std::min)(sizeof(bits), sizeof(actor->boolFlags)));
    return bits;
}

void setBits(RE::Actor* actor, std::uint32_t bits) {
    std::memcpy(&actor->boolFlags, &bits, (std::min)(sizeof(bits), sizeof(actor->boolFlags)));
}

// 2 = can't die, 1 = only a player can kill it, 0 = mortal.
std::uint8_t standingOf(RE::Actor* actor) {
    const auto  bits = bitsOf(actor);
    const auto* npc = actor->GetNPC();
    if ((bits & kEssentialBit) || (npc && npc->IsEssential())) return 2;
    if ((bits & kProtectedBit) || (npc && npc->IsProtected())) return 1;
    return 0;
}

const char* standingName(std::uint8_t s) { return s == 2 ? "can't die" : s == 1 ? "can only be killed by a player" : "can die"; }

bool isUnique(RE::Actor* actor) {
    const auto* npc = actor->GetNPC();
    if (!npc) return false;
    std::uint32_t flags = 0;
    std::memcpy(&flags, &npc->actorData.actorBaseFlags, (std::min)(sizeof(flags), sizeof(npc->actorData.actorBaseFlags)));
    return (flags & kUniqueBit) != 0;
}

// ---------------------------------------------------------------------------------------
// Calmed and commanded creatures
// ---------------------------------------------------------------------------------------

bool hasSpell(RE::Actor* actor, std::uint32_t spell) {
    auto* list = actor->GetActiveEffectList();
    if (!list || !spell) return false;
    for (const auto& held : list->data) {
        const auto* e = held.get();
        if (e && e->spell && e->spell->GetFormID() == spell) return true;
    }
    return false;
}

bool toldKind(int archetype, std::uint32_t spell) {
    std::scoped_lock lock(g_mtx);
    return std::find(g_kinds.begin(), g_kinds.end(), archetype) != g_kinds.end() ||
           std::find(g_spells.begin(), g_spells.end(), spell) != g_spells.end();
}

// The effects our own character has running on the actors around it.
void lookEffects(clock::time_point now) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const bool weHost = g_weHost;
    for (const auto& r : objects::nearbyActors(kEffectRange)) {
        auto* actor = r->As<RE::Actor>();
        if (!actor || isDead(actor)) continue;
        auto* list = actor->GetActiveEffectList();
        if (!list) continue;
        const auto id = actor->GetFormID();
        for (const auto& held : list->data) {
            auto* e = held.get();
            const auto* setting = e && e->effect ? e->effect->effectSetting : nullptr;
            if (!setting || !e->spell) continue;
            const auto caster = e->caster.get();
            if (caster.get() != player) continue;
            std::uint32_t flags = 0;
            std::memcpy(&flags, &e->flags, (std::min)(sizeof(flags), sizeof(e->flags)));
            if (flags & (static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kInactive) |
                         static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kDispelled)))
                continue;
            std::int32_t archetype = -1;
            std::memcpy(&archetype, &setting->data.archetype, (std::min)(sizeof(archetype), sizeof(setting->data.archetype)));
            const auto spell = e->spell->GetFormID();
            if (!toldKind(archetype, spell)) {
                // What else our character puts on others (a weapon's own effects, poisons):
                // named once, so a calm the game does another way shows up in the log.
                if (g_loggedOther.size() < 200 && g_loggedOther.insert(spell).second)
                    LOG_D(Sync, "allies: our character's {} (effect {}, kind {}) is on {:08X} ({}); not a calming or commanding "
                                "kind, not told (ally_effect_kinds, ally_effect_spells)",
                          nameOfForm(spell), nameOfForm(setting->GetFormID()), archetype, id, nameOf(actor));
                continue;
            }
            const EffectKey key{id, spell};
            auto it = g_ownEffects.find(key);
            if (it != g_ownEffects.end()) {
                it->second.seenAt = now;
                continue;
            }
            const auto hostId = npcs::hostIdOf(id, weHost);
            if (!hostId) {
                if (g_logs < 300) {
                    ++g_logs;
                    LOG_I(Sync, "allies: our character's {} is on {:08X} ({}), an actor the others don't know; not told",
                          nameOfForm(spell), id, nameOf(actor));
                }
                g_ownEffects[key] = {0, setting->GetFormID(), now};
                continue;
            }
            g_ownEffects[key] = {hostId, setting->GetFormID(), now};
            ++g_effectsTold;
            tell({kNoPlayer, AllyKind::Effect, hostId, spell, setting->GetFormID(), 1, {}});
            LOG_I(Sync, "allies: our character put {} (effect {}, kind {}) on {:08X} ({}); the others put the same on theirs",
                  nameOfForm(spell), nameOfForm(setting->GetFormID()), archetype, id, nameOf(actor));
        }
    }
    // One that is gone from an actor still standing here ended early (or ran out): taken
    // off in the other games too. A second "off" does nothing there.
    for (auto it = g_ownEffects.begin(); it != g_ownEffects.end();) {
        if (it->second.seenAt == now) {
            ++it;
            continue;
        }
        auto* actor = loadedActor(it->first.actor);
        if (actor && it->second.hostActor) {
            ++g_effectsEnded;
            tell({kNoPlayer, AllyKind::Effect, it->second.hostActor, it->first.spell, it->second.effect, 0, {}});
            LOG_I(Sync, "allies: {} is no longer on {:08X} ({}); the others take it off theirs", nameOfForm(it->first.spell),
                  it->first.actor, nameOf(actor));
        }
        it = g_ownEffects.erase(it);
    }
}

void applyEffect(const AllyEvent& e) {
    ++g_effectsHeard;
    const auto ours = npcs::ourIdOf(e.actor, g_weHost);
    auto* actor = loadedActor(ours);
    auto* form = RE::TESForm::GetFormByID(e.a);
    if (!actor || isDead(actor) || !form || !form->As<RE::SpellItem>()) {
        ++g_effectsMissed;
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "allies: {}'s {} {} the host's {:08X}: {}; nothing done here", who(e.player), nameOfForm(e.a),
                  e.value ? "is on" : "is off", e.actor,
                  !actor ? "that actor is not loaded in our game"
                         : isDead(actor) ? "it is dead here" : "the spell is not a spell record of our game");
        }
        return;
    }
    if (!e.value) {
        const bool had = hasSpell(actor, e.a);
        if (had) intro_skip::runConsole(std::format("{}.cf \"Actor.DispelSpell\" {:08X}", consoleId(ours), e.a));
        LOG_I(Sync, "allies: {}'s {} ended on {:08X} ({}); {}", who(e.player), nameOfForm(e.a), ours, nameOf(actor),
              had ? "taken off ours (console call sent)" : "ours no longer had it");
        return;
    }
    if (hasSpell(actor, e.a)) {
        LOG_D(Sync, "allies: {}'s {} is on {:08X} ({}) here already", who(e.player), nameOfForm(e.a), ours, nameOf(actor));
        return;
    }
    // Cast by that player's stand-in when it stands here (the creature is then calm towards
    // "them"); by the creature on itself otherwise.
    auto* body = bodyOf(e.player);
    auto* caster = body ? body : actor;
    // Through the console's CallFunction: our own script calls with an object as argument
    // were thrown out by the game ("Type mismatch", Dec 22). Looked at again in a moment.
    intro_skip::runConsole(std::format("{}.cf \"Actor.DoCombatSpellApply\" {:08X} {:08X}", consoleId(caster->GetFormID()), e.a, ours));
    if (g_pending.size() < 64) g_pending.push_back({ours, e.a, caster->GetFormID(), e.player, clock::now()});
    LOG_I(Sync, "allies: {} put {} on the host's {:08X}; the same is put on ours {:08X} ({}), cast by {} (console call sent)",
          who(e.player), nameOfForm(e.a), e.actor, ours, nameOf(actor),
          body ? "that player's stand-in" : "the actor itself (no stand-in of that player here)");
}

void checkPending(clock::time_point now) {
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        if (now - it->at < std::chrono::milliseconds(1500)) {
            ++it;
            continue;
        }
        auto* actor = loadedActor(it->actor);
        if (actor && !isDead(actor)) {
            if (hasSpell(actor, it->spell)) {
                ++g_effectsDone;
                LOG_I(Sync, "allies: {} is on {:08X} ({}) now; in a fight: {}", nameOfForm(it->spell), it->actor, nameOf(actor),
                      actor->IsInCombat() ? "yes" : "no");
            } else {
                auto* caster = loadedActor(it->caster);
                const bool sent = scriptApplySpell(caster ? caster : actor, it->spell, actor);
                LOG_W(Sync, "allies: {} is NOT on {:08X} ({}) 1.5 s after the console call; our own script call {}",
                      nameOfForm(it->spell), it->actor, nameOf(actor), sent ? "sent" : "REFUSED");
            }
        }
        it = g_pending.erase(it);
    }
}

// ---------------------------------------------------------------------------------------
// Who can't die
// ---------------------------------------------------------------------------------------

// Host: how the actors around us stand. Everyone who can't die or is protected is told;
// a mortal one only when it is a named person (a guest's game may protect it) or when it
// was told otherwise before.
void lookStanding() {
    for (const auto& r : objects::nearbyActors(kStandingRange)) {
        auto* actor = r->As<RE::Actor>();
        if (!actor || isDead(actor)) continue;
        const auto id = actor->GetFormID();
        const auto standing = standingOf(actor);
        const auto it = g_toldStanding.find(id);
        if (it != g_toldStanding.end() && it->second == standing) continue;
        if (it == g_toldStanding.end() && standing == 0 && !isUnique(actor)) continue;
        if (g_toldStanding.size() > 20000) g_toldStanding.clear();
        const bool first = it == g_toldStanding.end();
        g_toldStanding[id] = standing;
        ++g_standingTold;
        tell({kNoPlayer, AllyKind::Standing, id, 0, 0, standing, {}});
        if (g_logs < 400 && (!first || standing != 0)) {
            ++g_logs;
            LOG_I(Sync, "allies: {:08X} ({}) {} in our game{}; the guests' copies are made the same", id, nameOf(actor),
                  standingName(standing), first ? "" : " now");
        }
    }
}

// Guest: our copies are made to stand as the host's do.
void holdStanding() {
    for (const auto& [hostId, want] : g_wantStanding) {
        const auto ours = npcs::ourIdOf(hostId, false);
        auto* actor = loadedActor(ours);
        if (!actor || isDead(actor)) continue;
        const auto bits = bitsOf(actor);
        std::uint32_t wanted = bits & ~(kEssentialBit | kProtectedBit);
        if (want == 2) wanted |= kEssentialBit;
        else if (want == 1) wanted |= kProtectedBit;
        if (wanted == bits) continue;
        const bool first = g_wasBits.try_emplace(ours, bits).second;
        setBits(actor, wanted);
        ++g_standingSet;
        if (first && g_logs < 400) {
            ++g_logs;
            const auto* npc = actor->GetNPC();
            LOG_I(Sync, "allies: the host's {:08X} ({}) {}; our copy {:08X} was {}{} and is made the same for the session",
                  hostId, nameOf(actor), standingName(want), ours,
                  (bits & kEssentialBit) ? "unable to die" : (bits & kProtectedBit) ? "protected" : "mortal",
                  npc && npc->IsEssential() && want != 2 ? " (its record says it can't die: that part we can't change)" : "");
        }
    }
}

void restoreStanding() {
    int restored = 0;
    for (const auto& [ours, bits] : g_wasBits) {
        auto* form = RE::TESForm::GetFormByID(ours);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        if (!actor || actor->IsDeleted()) continue;
        const auto now = bitsOf(actor);
        setBits(actor, (now & ~(kEssentialBit | kProtectedBit)) | (bits & (kEssentialBit | kProtectedBit)));
        ++restored;
    }
    if (restored) LOG_I(Sync, "allies: {} actors can die (or not) again as our own game had them", restored);
    g_wasBits.clear();
}

// ---------------------------------------------------------------------------------------
// Companions
// ---------------------------------------------------------------------------------------

bool isHostCompanion(std::uint32_t ref) {
    const auto list = npcs::hostCompanions();
    return std::find(list.begin(), list.end(), ref) != list.end();
}

void release(std::uint32_t ref, Follow& f, const char* why) {
    // The game's own "follow me again", as its command menu does it.
    intro_skip::runConsole(std::format("cqf Followers \"FollowersScript.FollowerFollow\" {:08X}", ref));
    tell({kNoPlayer, AllyKind::Follow, ref, f.player, 0, 0, {}});
    auto* actor = loadedActor(ref);
    hud(std::format("{} follows you again.", actor ? nameOf(actor) : std::string("Your companion")));
    LOG_I(Sync, "allies: our companion {:08X} ({}) follows us again ({}); it had followed {}", ref,
          actor ? nameOf(actor) : std::string("not loaded"), why, who(f.player));
}

// Host: a guest's wish about one of our companions.
void hostFollowWish(const AllyEvent& e) {
    ++g_followAsks;
    auto* actor = loadedActor(e.actor);
    if (!actor || !isHostCompanion(e.actor)) {
        LOG_I(Sync, "allies: {} asked our {:08X} to {}, but that is {}; nothing done", who(e.player), e.actor,
              e.value ? "follow them" : "come back to us", actor ? "not one of our companions" : "not loaded in our game");
        return;
    }
    const auto it = g_follow.find(e.actor);
    if (!e.value) {
        if (it == g_follow.end() || it->second.player != e.player) return;
        release(e.actor, it->second, "that player sent it back");
        g_follow.erase(it);
        return;
    }
    Follow f;
    f.player = e.player;
    f.bodySeenAt = clock::now();
    g_follow[e.actor] = f;
    tell({kNoPlayer, AllyKind::Follow, e.actor, e.player, 0, 1, {}});
    hud(std::format("{} follows {} now.", nameOf(actor), who(e.player)));
    LOG_I(Sync, "allies: our companion {:08X} ({}) follows {} from now on: it is told to wait in our game and walked after "
                "that player's stand-in",
          e.actor, nameOf(actor), who(e.player));
}

// Host: the companions that follow a guest are kept near that guest's stand-in.
void hostFollowTick(clock::time_point now) {
    for (auto it = g_follow.begin(); it != g_follow.end();) {
        auto& f = it->second;
        const auto ref = it->first;
        auto* actor = loadedActor(ref);
        auto* body = bodyOf(f.player);
        if (body) f.bodySeenAt = now;
        // Its player left the session or the area for good: back to us.
        if (!isHostCompanion(ref) || now - f.bodySeenAt > std::chrono::seconds(180)) {
            release(ref, f, isHostCompanion(ref) ? "that player has been away for three minutes" : "it is no companion of ours any more");
            it = g_follow.erase(it);
            continue;
        }
        ++it;
        if (!actor || !body || isDead(actor)) continue;
        if (!f.waitSent) {
            f.waitSent = true;
            // The game's own "wait here": its follow package stops pulling it back to us.
            intro_skip::runConsole(std::format("cqf Followers \"FollowersScript.FollowerWait\" {:08X}", ref));
        }
        const float away = dist(actor->GetPosition(), body->GetPosition());
        if (away < 5.f * kUnits) continue;
        if (away > 60.f * kUnits || actor->parentCell != body->parentCell) {
            // Too far to walk (or behind a door): put next to the stand-in.
            if (away > 25.f * kUnits && now - f.jumpAt > std::chrono::seconds(8)) {
                f.jumpAt = now;
                const bool sent = scriptMoveNear(actor, body, 90.f, 60.f, 0.f);
                LOG_I(Sync, "allies: our companion {:08X} ({}) is {:.0f} m from {}'s stand-in; put next to it: {}", ref,
                      nameOf(actor), away / kUnits, who(f.player), sent ? "call sent" : "call REFUSED");
                continue;
            }
        }
        if (now - f.pushAt < std::chrono::milliseconds(1500)) continue;
        f.pushAt = now;
        ++g_followPushes;
        // Actor.PathToReference(target, speed): it walks or runs there by itself.
        intro_skip::runConsole(std::format("{}.cf \"Actor.PathToReference\" {:08X} {}", consoleId(ref), body->GetFormID(),
                                           away > 12.f * kUnits ? "1.0" : "0.6"));
        if (g_followPushes <= 5 || g_followPushes % 40 == 0)
            LOG_D(Sync, "allies: our companion {:08X} ({}) is {:.1f} m from {}'s stand-in; sent after it ({} times so far)", ref,
                  nameOf(actor), away / kUnits, who(f.player), g_followPushes);
    }
}

// Host: a guest wants to look into one of our companions.
void hostInventoryWish(const AllyEvent& e) {
    ++g_tradeAsks;
    auto* actor = loadedActor(e.actor);
    std::map<std::uint32_t, std::int32_t> sums;
    if (!actor || !isHostCompanion(e.actor) || !containers::sums(e.actor, sums)) {
        LOG_I(Sync, "allies: {} asked what our {:08X} carries, but that is {}; no answer", who(e.player), e.actor,
              !actor ? "not loaded in our game" : !isHostCompanion(e.actor) ? "not one of our companions" : "an actor without an item list");
        return;
    }
    AllyEvent out{kNoPlayer, AllyKind::Inventory, e.actor, e.player, 0, 1, {}};
    int total = 0;
    for (const auto& [item, count] : sums) {
        if (count <= 0 || out.items.size() >= kMaxAllyItems) continue;
        out.items.push_back({item, count});
        total += count;
    }
    LOG_I(Sync, "allies: {} asked what our companion {:08X} ({}) carries: {} kinds of items, {} in all; told", who(e.player),
          e.actor, nameOf(actor), out.items.size(), total);
    tell(std::move(out));
}

// Guest: what the host's companion carries; our copy is made to carry the same, and opened
// if it was us who asked.
void guestInventory(const AllyEvent& e) {
    ++g_tradeAnswers;
    const auto ours = npcs::ourIdOf(e.actor, false);
    auto* actor = loadedActor(ours);
    std::map<std::uint32_t, std::int32_t> mine;
    if (!actor || !containers::sums(ours, mine)) {
        LOG_I(Sync, "allies: the host told what its companion {:08X} carries, but our copy is {}; nothing done", e.actor,
              actor ? "without an item list" : "not loaded here");
        if (e.a == g_me.load()) hud("That companion is not close enough.");
        return;
    }
    std::map<std::uint32_t, std::int32_t> theirs;
    for (const auto& it : e.items)
        if (it.count > 0) theirs[it.item] += it.count;
    const auto target = consoleId(ours);
    int calls = 0, added = 0, removed = 0;
    for (const auto& [item, count] : theirs) {
        const auto have = mine.count(item) ? mine[item] : 0;
        if (have >= count || calls >= 150) continue;
        auto* f = RE::TESForm::GetFormByID(item);
        if (!f || f->Is(RE::ENUM_FORM_ID::kLVLI)) continue;
        intro_skip::runConsole(std::format("{}.additem {:08X} {}", target, item, count - have));
        ++calls;
        added += count - have;
    }
    for (const auto& [item, have] : mine) {
        const auto want = theirs.count(item) ? theirs[item] : 0;
        if (have <= want || calls >= 150) continue;
        intro_skip::runConsole(std::format("{}.removeitem {:08X} {}", target, item, have - want));
        ++calls;
        removed += have - want;
    }
    if (calls) ++g_tradeFixes;
    const bool forUs = e.a == g_me.load();
    LOG_I(Sync, "allies: the host's companion {:08X} ({}) carries {} kinds of items; our copy {:08X} {}{}", e.actor,
          nameOf(actor), theirs.size(), ours,
          calls ? std::format("was given {} and lost {} things to carry the same", added, removed) : std::string("carried the same already"),
          forUs ? "; it is opened for us in a moment" : "");
    if (forUs) g_openDue.push_back({ours, clock::now() + std::chrono::milliseconds(calls ? 500 : 100)});
}

// The host's companion our character stands next to (our copy of it), nearest first.
RE::Actor* companionInReach() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return nullptr;
    const auto  here = player->GetPosition();
    RE::Actor*  best = nullptr;
    float       bestAway = g_reach.load() * kUnits;
    for (const auto& r : objects::nearbyActors(g_reach.load() + 1.f)) {
        auto* actor = r->As<RE::Actor>();
        if (!actor || isDead(actor) || !npcs::companionBlocked(actor->GetFormID())) continue;
        const float away = dist(here, actor->GetPosition());
        if (away < bestAway) {
            bestAway = away;
            best = actor;
        }
    }
    return best;
}

// Guest: the two keys.
void guestKeys(clock::time_point now) {
    auto* ui = RE::UI::GetSingleton();
    const bool typing = overlay::isOpen() || (ui && ui->menuMode != 0);
    const bool follow = !typing && overlay::keyHeld(g_followKey.load());
    const bool trade = !typing && overlay::keyHeld(g_tradeKey.load());
    const bool followPressed = follow && !g_followKeyWas, tradePressed = trade && !g_tradeKeyWas;
    g_followKeyWas = follow;
    g_tradeKeyWas = trade;
    if (!followPressed && !tradePressed) return;
    if (now - g_askedAt < std::chrono::milliseconds(800)) return;
    auto* actor = companionInReach();
    if (!actor) {
        LOG_D(Sync, "allies: companion key pressed, but none of the host's companions stands within {:.0f} m", g_reach.load());
        return;
    }
    g_askedAt = now;
    const auto ours = actor->GetFormID();
    const auto hostId = npcs::hostIdOf(ours, false);
    if (!hostId) return;
    if (followPressed) {
        const auto said = g_followSaid.find(hostId);
        const bool mine = said != g_followSaid.end() && said->second == g_me.load();
        tell({kNoPlayer, AllyKind::Follow, hostId, 0, 0, static_cast<std::uint8_t>(mine ? 0 : 1), {}});
        hud(mine ? std::format("Sending {} back to the host...", nameOf(actor)) : std::format("Asking {} to follow you...", nameOf(actor)));
        LOG_I(Sync, "allies: follow key pressed next to the host's companion {:08X} ({}); the host is asked to {}", hostId,
              nameOf(actor), mine ? "take it back" : "let it follow us");
    } else {
        tell({kNoPlayer, AllyKind::Inventory, hostId, 0, 0, 0, {}});
        LOG_I(Sync, "allies: trade key pressed next to the host's companion {:08X} ({}); the host is asked what it carries",
              hostId, nameOf(actor));
    }
}

void applyFollowSaid(const AllyEvent& e) {
    const auto player = static_cast<PlayerId>(e.a);
    auto* actor = loadedActor(npcs::ourIdOf(e.actor, false));
    const auto name = actor ? nameOf(actor) : std::string("The host's companion");
    if (e.value) {
        g_followSaid[e.actor] = player;
        hud(std::format("{} follows {} now.", name, who(player)));
    } else {
        g_followSaid.erase(e.actor);
        if (e.player != kNoPlayer) hud(std::format("{} follows the host again.", name));
    }
    LOG_I(Sync, "allies: the host's companion {:08X} ({}) follows {}", e.actor, name, e.value ? who(player) : std::string("the host again"));
}

void publishDebug() {
    std::vector<std::string> lines;
    lines.push_back(std::format("allies: effects {} told, {} ended, {} heard ({} seen to be on, {} not done); who can't die: {}",
                                g_effectsTold, g_effectsEnded, g_effectsHeard, g_effectsDone, g_effectsMissed,
                                g_weHost ? std::format("{} told", g_standingTold)
                                         : std::format("{} heard, {} copies changed", g_standingHeard, g_standingSet)));
    lines.push_back(std::format("allies: companions: {} follow wishes, {} follow a guest now, {} times sent after one; inventory: "
                                "{} wishes, {} answers, {} copies made the same; signals: {} of ours left to the host, {} set off "
                                "in our own game only",
                                g_followAsks, g_weHost ? g_follow.size() : g_followSaid.size(), g_followPushes, g_tradeAsks,
                                g_tradeAnswers, g_tradeFixes, g_callsDefused.load(), g_callsOwn.load()));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_effectsOn = s.syncAllies;
    g_companionsOn = s.companionShare;
    g_standingOn = s.syncEssential;
    g_callsOn = s.syncCalls;
    g_followKey = s.companionFollowKey > 0 ? s.companionFollowKey : 0x4B;
    g_tradeKey = s.companionTradeKey > 0 ? s.companionTradeKey : 0x4C;
    g_reach = std::clamp(s.companionReach, 1.f, 15.f);
    setList(g_callGuns, s.callGuns);
    setList(g_callThrowsHost, s.callThrowsHost);
    setList(g_callThrowsOwn, s.callThrowsOwn);
    std::scoped_lock lock(g_mtx);
    g_kinds = s.allyEffectKinds;
    g_spells = s.allyEffectSpells;
}

void install() {
    if (g_installed.exchange(true)) return;
    const auto key = [](int k) {
        return (k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9') ? std::string(1, static_cast<char>(k)) : std::format("key {:02X}", k);
    };
    std::string kinds;
    {
        std::scoped_lock lock(g_mtx);
        for (const int k : g_kinds) kinds += std::format(" {}", k);
        for (const auto id : g_spells) kinds += std::format(" spell {:08X}", id);
    }
    LOG_I(Sync, "allies: sync_allies {} (effect kinds told:{}), companion_share {} (follow key {}, trade key {}, within {:.0f} m), "
                "sync_essential {}, sync_calls {}",
          g_effectsOn.load(), kinds.empty() ? " none" : kinds, g_companionsOn.load(), key(g_followKey.load()), key(g_tradeKey.load()),
          g_reach.load(), g_standingOn.load(), g_callsOn.load());
    // The signals by name, so a wrong id in the INI shows at once.
    const auto list = [](const char* what, const std::array<std::atomic<std::uint32_t>, kMaxCalls>& ids) {
        std::string text;
        for (const auto& e : ids) {
            const auto id = e.load();
            if (!id) continue;
            auto* form = RE::TESForm::GetFormByID(id);
            text += std::format(" {}{}", nameOfForm(id), form && form->Is(RE::ENUM_FORM_ID::kWEAP) ? "" : " (NOT a weapon of this game)");
        }
        LOG_I(Sync, "allies: {}:{}", what, text.empty() ? " none" : text);
    };
    list("signal guns, set off by the host's game (call_guns)", g_callGuns);
    list("signal grenades, set off by the host's game (call_throws_host)", g_callThrowsHost);
    list("signal grenades, set off by the caller's own game (call_throws_own)", g_callThrowsOwn);
}

void setRole(bool weHost, PlayerId me) {
    g_weHost = weHost;
    g_me = me;
}

std::vector<AllyEvent> take() {
    g_active = true;
    std::vector<AllyEvent> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const AllyEvent& e) {
    if (!e.actor) return;
    const bool weHost = g_weHost;
    switch (e.kind) {
        case AllyKind::Effect:
            if (g_effectsOn) applyEffect(e);
            break;
        case AllyKind::Follow:
            if (!g_companionsOn) break;
            if (weHost) hostFollowWish(e);
            else applyFollowSaid(e);
            break;
        case AllyKind::Standing:
            if (weHost || !g_standingOn) break;
            ++g_standingHeard;
            if (g_wantStanding.size() < 20000 || g_wantStanding.count(e.actor)) g_wantStanding[e.actor] = e.value;
            break;
        case AllyKind::Inventory:
            if (!g_companionsOn) break;
            if (weHost && e.value == 0) hostInventoryWish(e);
            else if (!weHost && e.value == 1) guestInventory(e);
            break;
    }
}

void onFrame() {
    if (!g_active || !g_installed) return;
    const auto now = clock::now();
    if (load_watch::loading()) {
        // Behind the loading screen stands another place (or another save): what we knew
        // about the effects around us is of no use there.
        g_ownEffects.clear();
        g_pending.clear();
        g_openDue.clear();
        return;
    }
    const bool weHost = g_weHost;
    if (g_effectsOn) {
        if (now - g_effectsAt >= std::chrono::milliseconds(400)) {
            g_effectsAt = now;
            lookEffects(now);
        }
        if (!g_pending.empty() && now - g_pendingAt >= std::chrono::milliseconds(300)) {
            g_pendingAt = now;
            checkPending(now);
        }
    }
    if (g_standingOn && now - g_standingAt >= std::chrono::seconds(1)) {
        g_standingAt = now;
        if (weHost) lookStanding();
        else holdStanding();
    }
    if (g_companionsOn) {
        if (weHost) {
            if (!g_follow.empty() && now - g_followAt >= std::chrono::milliseconds(500)) {
                g_followAt = now;
                hostFollowTick(now);
            }
        } else {
            guestKeys(now);
            for (auto it = g_openDue.begin(); it != g_openDue.end();) {
                if (now < it->at) {
                    ++it;
                    continue;
                }
                auto* actor = loadedActor(it->actor);
                const bool sent = actor && scriptOpenInventory(actor);
                LOG_I(Sync, "allies: opening what our copy {:08X} of the host's companion carries: {}; what we move goes to the "
                            "host's companion like a container's",
                      it->actor, sent ? "call sent" : actor ? "call REFUSED" : "it is no longer loaded");
                it = g_openDue.erase(it);
            }
        }
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        publishDebug();
    }
}

void clear() {
    g_active = false;
    // Our companions come back to us.
    for (auto& [ref, f] : g_follow) release(ref, f, "the session is over");
    g_follow.clear();
    g_followSaid.clear();
    restoreStanding();
    g_toldStanding.clear();
    g_wantStanding.clear();
    g_ownEffects.clear();
    g_pending.clear();
    g_openDue.clear();
    g_ownCallUntilMs = 0;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

bool isCallGun(std::uint32_t weapon) { return g_callsOn.load(std::memory_order_relaxed) && inList(g_callGuns, weapon); }

bool hostRuns(std::uint32_t weapon) { return inList(g_callGuns, weapon) || inList(g_callThrowsHost, weapon); }

bool isCall(std::uint32_t weapon) {
    return g_callsOn.load(std::memory_order_relaxed) && (hostRuns(weapon) || inList(g_callThrowsOwn, weapon));
}

bool defuseOwn(std::uint32_t weapon) {
    if (!isCall(weapon) || !hostRuns(weapon) || !g_active.load(std::memory_order_relaxed) || g_weHost.load(std::memory_order_relaxed))
        return false;
    g_callsDefused.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool setOffHere(std::uint32_t weapon) { return isCall(weapon) && hostRuns(weapon) && g_weHost.load(std::memory_order_relaxed); }

void ownCallWentOff(std::uint32_t weapon) {
    if (!isCall(weapon) || hostRuns(weapon)) return;
    g_callsOwn.fetch_add(1, std::memory_order_relaxed);
    g_ownCallUntilMs = nowMs() + 240000;
    LOG_I(Sync, "allies: our own {} went off; it is set off in our game only, and what our game creates in the next four "
                "minutes (a vertibird and its crew) is ours{}",
          nameOfForm(weapon), g_weHost ? "" : ": not hidden, though the host's game doesn't have it");
}

bool keepOwnSpawns() { return nowMs() < g_ownCallUntilMs.load(std::memory_order_relaxed); }

bool cantDie(RE::Actor* actor) { return actor && standingOf(actor) == 2; }

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::allies
