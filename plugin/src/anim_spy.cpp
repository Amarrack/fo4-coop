#include "anim_spy.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_set>

#include "diag.h"

namespace wp::plugin::anim_spy {
namespace {

std::atomic<bool>                g_enabled{true};
std::atomic<const RE::TESRace*>  g_race{nullptr};
thread_local const char*         t_origin = nullptr;

std::mutex                       g_mtx;
std::unordered_set<std::string>  g_seenStandIn, g_seenNpc;
constexpr std::size_t kMaxStandInLines = 400;
constexpr std::size_t kMaxNpcLines = 400;

// The values the game's own NPC animation is known or suspected to pick its gait, weapon
// stance and attacks from. Names the graph lacks are left out.
std::string graphValues(const RE::IAnimationGraphManagerHolder* holder) {
    static const RE::BSFixedString kFloats[] = {"Speed", "SpeedSmoothed", "SampledSpeed", "Direction", "fSpeedWalk",
                                                "fSpeedRun", "WalkSpeedMult", "JogSpeedMult", "RunSpeedMult",
                                                "fLocomotionWalkPlaybackSpeed", "fLocomotionJogPlaybackSpeed",
                                                "fLocomotionRunPlaybackSpeed"};
    static const RE::BSFixedString kInts[] = {"iState", "iLocomotionSpeedState", "iSyncLocomotionSpeed", "iSyncWalkRun",
                                              "iSyncSneakWalkRun", "iSyncIdleLocomotion", "iSyncSprintState",
                                              "iSyncRunDirection", "iSyncDirection", "iSyncForwardBackward",
                                              "iSyncTurnState", "iSyncReadyAlertRelaxed", "iSyncGunDown",
                                              "iSyncSightedState", "iSyncFireState", "iIsInSneak", "iIsPlayer",
                                              "iMeleeState", "iAttackState", "iRifleDrawnStateID", "CurrentJumpState"};
    static const RE::BSFixedString kBools[] = {"IsSprinting", "IsPlayer", "IsNPC", "IsAttackReady", "bEquipOk",
                                               "bShouldBeDrawn", "IsSneaking", "bAimActive", "isReloading", "isFiring"};
    std::string out;
    for (const auto& name : kFloats) {
        float v = 0;
        if (holder->GetGraphVariableImplFloat(name, v)) out += std::format("{}={:.1f} ", name.c_str(), v);
    }
    for (const auto& name : kInts) {
        std::int32_t v = 0;
        if (holder->GetGraphVariableImplInt(name, v)) out += std::format("{}={} ", name.c_str(), v);
    }
    for (const auto& name : kBools) {
        bool v = false;
        if (holder->GetGraphVariableImplBool(name, v)) out += std::format("{}={} ", name.c_str(), v ? 1 : 0);
    }
    return out;
}

// Movement and weapon state as one number, for telling apart states already recorded.
std::uint64_t stateKey(const RE::IAnimationGraphManagerHolder* holder, const RE::Actor* actor, float speed) {
    static const RE::BSFixedString kInts[] = {"iState", "iLocomotionSpeedState", "iSyncLocomotionSpeed", "iSyncWalkRun",
                                              "iSyncIdleLocomotion", "iSyncSprintState"};
    std::uint64_t key = speed < 5.f ? 0u : 1u + static_cast<std::uint64_t>((std::min)(speed, 700.f) / 75.f);
    for (const auto& name : kInts) {
        std::int32_t v = 0;
        holder->GetGraphVariableImplInt(name, v);
        key = key * 31u + static_cast<std::uint64_t>(static_cast<std::uint32_t>(v) & 0xFFu);
    }
    // Movement bits without the four direction bits, which only multiply the lines.
    key = key * 16411u + (static_cast<std::uint64_t>(actor->moveMode) & ~std::uint64_t{0xF});
    key = key * 7u + static_cast<std::uint64_t>(actor->weaponState);
    key = key * 17u + static_cast<std::uint64_t>(actor->gunState);
    return key;
}

std::atomic<std::uint32_t>       g_npcCalls{0}, g_standInCalls{0};
std::unordered_set<std::uint64_t> g_sampledNpc, g_sampledStandIn;  // under g_mtx
constexpr std::size_t kMaxSamples = 300;

}  // namespace

void setEnabled(bool on) { g_enabled = on; }
void setPlayerRace(const RE::TESRace* race) { g_race = race; }

Origin::Origin(const char* label) : prev_(t_origin) { t_origin = label; }
Origin::~Origin() { t_origin = prev_; }
const char* currentOrigin() { return t_origin; }

std::string actorState(const RE::Actor* actor) {
    if (!actor) return "no actor";
    // The two raw state words as well, in case a field sits elsewhere in this game version.
    std::uint32_t raw[2] = {0, 0};
    std::memcpy(raw, reinterpret_cast<const std::byte*>(static_cast<const RE::ActorState*>(actor)) + 8, sizeof(raw));
    return std::format("move mode {:04X}, force run {}, force sneak {}, weapon state {}, gun state {}, stance {}, "
                       "melee attack state {}, want blocking {}, raw {:08X} {:08X}",
                       static_cast<unsigned>(actor->moveMode), static_cast<unsigned>(actor->forceRun),
                       static_cast<unsigned>(actor->forceSneak), static_cast<unsigned>(actor->weaponState),
                       static_cast<unsigned>(actor->gunState), static_cast<unsigned>(actor->stance),
                       static_cast<unsigned>(actor->meleeAttackState), static_cast<unsigned>(actor->wantBlocking), raw[0],
                       raw[1]);
}

void onActorEvent(const RE::IAnimationGraphManagerHolder* holder, const RE::BSFixedString& event, bool taken,
                  bool standIn) {
    if (!g_enabled.load(std::memory_order_relaxed) || !holder) return;
    const char* text = event.c_str();
    if (!text || !*text) return;
    const auto* actor = static_cast<const RE::Actor*>(holder);
    const char* origin = t_origin;

    if (standIn) {
        // One line per distinct event, answer and origin.
        std::string key = std::format("{}|{}|{}", text, taken ? 1 : 0, origin ? origin : "game");
        {
            std::scoped_lock lock(g_mtx);
            if (g_seenStandIn.size() >= kMaxStandInLines || !g_seenStandIn.insert(std::move(key)).second) return;
        }
        LOG_I(Anim, "stand-in {:08X} got '{}' ({}) from {}; {}", actor->GetFormID(), text, taken ? "taken" : "NOT taken",
              origin ? origin : "the game itself", actorState(actor));
        return;
    }

    // A real NPC: only bodies like ours, one line per distinct event and answer.
    const auto* race = g_race.load(std::memory_order_relaxed);
    if (!race || actor->race != race) return;
    std::string key = std::format("{}|{}", text, taken ? 1 : 0);
    {
        std::scoped_lock lock(g_mtx);
        if (g_seenNpc.size() >= kMaxNpcLines || !g_seenNpc.insert(std::move(key)).second) return;
    }
    LOG_I(Anim, "the game sent '{}' to NPC {:08X} ({}); {}; its values: {}", text, actor->GetFormID(),
          taken ? "taken" : "NOT taken", actorState(actor), graphValues(holder));
}

void sample(const RE::IAnimationGraphManagerHolder* holder, bool standIn) {
    if (!g_enabled.load(std::memory_order_relaxed) || !holder) return;
    // Not every update: one in seven for NPCs (a prime, so every actor gets its turn),
    // one in five for stand-ins.
    if (standIn) {
        if (g_standInCalls.fetch_add(1, std::memory_order_relaxed) % 5 != 0) return;
    } else if (g_npcCalls.fetch_add(1, std::memory_order_relaxed) % 7 != 0) {
        return;
    }
    const auto* actor = static_cast<const RE::Actor*>(holder);
    if (!standIn) {
        const auto* race = g_race.load(std::memory_order_relaxed);
        if (!race || actor->race != race) return;
    }
    static const RE::BSFixedString kSpeed("Speed");
    float speed = 0;
    if (!holder->GetGraphVariableImplFloat(kSpeed, speed)) return;  // no graph yet
    const auto key = stateKey(holder, actor, speed);
    {
        std::scoped_lock lock(g_mtx);
        auto& seen = standIn ? g_sampledStandIn : g_sampledNpc;
        if (seen.size() >= kMaxSamples || !seen.insert(key).second) return;
    }
    // The record it was placed from tells a left-over stand-in from the game's own people.
    const auto* npc = const_cast<RE::Actor*>(actor)->GetNPC();
    LOG_I(Anim, "{} {:08X} (record {:08X}) state: {}; its values: {}", standIn ? "stand-in" : "NPC", actor->GetFormID(),
          npc ? npc->GetFormID() : 0u, actorState(actor), graphValues(holder));
}

}  // namespace wp::plugin::anim_spy
