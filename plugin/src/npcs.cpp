#include "npcs.h"
#include "combat_fx.h"
#include "status.h"
#include "diag.h"
#include "dlc.h"
#include "intro_skip.h"
#include "objects.h"
#include "throwables.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "aggro.h"
#include "anim_drive.h"
#include "anim_spy.h"
#include "containers.h"
#include "crash_log.h"
#include "furniture.h"
#include "main_thread.h"
#include "looks.h"
#include "hazards.h"
#include "party_hits.h"
#include "puppets.h"
#include "shots.h"
#include "triggers.h"
#include "drift_check.h"
#include "encounters.h"
#include "settlements.h"
#include "wp/anim_filter.h"
#include "wp/fling.h"
#include "wp/interpolation.h"
#include "quests.h"
#include "rewards.h"
#include "rtti_peek.h"
#include "xp.h"
#include "fx.h"
#include "papers.h"
#include "suit.h"
#include "gore.h"
#include "allies.h"
#include "legendary.h"
#include "zones.h"
#include "fates.h"

namespace wp::plugin::npcs {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kUnitsPerMeter = 70.f;

// INI
std::atomic<bool> g_on{true};
std::atomic<bool> g_legendarySwap{true};  // legendary_swap: a guest shows the host's kind of a legendary/plain enemy
std::atomic<int>  g_every{2};
std::atomic<float>       g_range{45.f * kUnitsPerMeter};
std::atomic<std::size_t> g_max{24};
std::atomic<bool> g_place{true};    // npc_place: 0 = only watch and log, touch nothing
std::atomic<bool> g_hold{true};     // npc_hold = events: our own game's events are refused
std::atomic<bool> g_events{true};   // npc_events: the host's events are replayed
std::atomic<bool> g_furniture{true};  // npc_furniture: the host's NPCs' chairs, beds, posts are shared
std::uint64_t g_seatsTold = 0, g_seatsIn = 0, g_seatsOut = 0, g_seatsFailed = 0;  // game thread
std::atomic<bool> g_anim{true};     // anim_sync
std::atomic<int>  g_stateEvery{5};  // seconds between state lines per actor
std::atomic<bool> g_health{true};   // npc_health: guests show the host's health on their copies
std::atomic<bool> g_deaths{true};   // npc_deaths: an actor dead on the host dies on guests
std::atomic<bool> g_damage{true};   // npc_damage: a guest's own hits are sent to the host
std::atomic<bool> g_playerDamage{true};  // player_damage
std::atomic<bool> g_robotParts{true};    // robot_parts: a robot's built-in parts (Automatron) follow the host's too
std::atomic<bool> g_gearOn{true};        // npc_gear: guests' copies wear and hold what the host's do
std::atomic<bool> g_spawned{true};       // npc_spawned: actors created while playing are sent / placed too
std::atomic<bool> g_suppress{true};      // npc_suppress_local: a guest hides the actors only its own game created
std::atomic<bool> g_flingGuard{false};   // npc_fling_guard: the host holds an actor its physics threw skywards on the ground
std::atomic<bool> g_restrain{false};     // npc_restrain: a guest's copies are also restrained by script
std::atomic<bool> g_cleanup{true};       // npc_cleanup: undo after a load what a save kept from a session
std::atomic<bool> g_bodies{true};        // npc_bodies: a guest's bodies are moved to where the host's lie
std::atomic<bool> g_companionTalk{false};  // guest_companion_talk: guests may talk to the host's companions
std::atomic<bool> g_gaitFix{true};         // npc_gait_fix: a refused move event is retried after MoveStart
std::atomic<int>  g_deadResend{15};        // npc_dead_resend: seconds between bursts that tell guests a body near them is dead (0 = off)
std::atomic<bool> g_fetch{true};           // npc_fetch: a copy our game keeps somewhere else is brought to where the host has it
std::atomic<bool> g_raise{true};           // npc_raise: a copy dead here but alive on the host is brought back to life
std::atomic<bool> g_nativeKill{true};      // npc_native_kill: when script kills fail, the game's own kill is called
std::atomic<int>  g_suppressAfter{2};      // npc_suppress_after: seconds an actor only our game has may stand before it is hidden
// The routine tier: calm actors beyond npc_range or over npc_max are still sent, a few times a
// second, so a far-off settler or guard does the same thing in every game.
std::atomic<float>       g_routineRange{0.f};   // npc_routine_range, in units; 0 = off
std::atomic<std::size_t> g_routineMax{32};      // npc_routine_max
std::atomic<int>         g_routineMs{330};      // npc_routine_ms: time between two reads of one of them
// A guest whose game runs the NPCs of its area for the players around it (wp/stewards.h).
std::atomic<bool>        g_steward{false};
// Guest, game thread: our references that show another game's actors right now.
std::unordered_set<std::uint32_t> g_mirroredRefs;

// The host's companions (game thread): actors in one of these factions, or these references.
std::vector<std::string>   g_companionFactionNames;
std::vector<std::uint32_t> g_companionRefs;
std::vector<const RE::TESFaction*> g_companionFactions;
bool                       g_companionFactionsLooked = false;

std::mutex       g_hitMtx;
std::vector<Hit> g_hits;  // under g_hitMtx
std::mutex                   g_varsMtx;
std::vector<anim_drive::Var> g_vars;  // the animation values to copy, in the session's order (under g_varsMtx)

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;  // under g_debugMtx

void publishDebug(std::vector<std::string> lines) {
    std::scoped_lock lock(g_debugMtx);
    g_debug = std::move(lines);
}

// Life states of the game (ACTOR_LIFE_STATE): 1 dying, 2 dead; 7 an essential actor that
// is down, 8 bleeding out.
bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

// What an actor wears and holds (playable weapons and armour, each with its parts), in one
// order on every PC so two lists can be compared.
// The parts built into the actor itself: an Automatron robot is put together from object
// mods on its own reference (head, torso, arms, legs, weapons, paint). Empty for everyone
// else, and when Automatron isn't loaded.
std::vector<std::uint32_t> partsOf(RE::Actor* actor) {
    std::vector<std::uint32_t> out;
    if (!g_robotParts || !dlc::has(Dlc::Automatron) || !actor || !actor->extraList) return out;
    if (auto* inst = actor->extraList->GetByType<RE::BGSObjectInstanceExtra>())
        for (const auto& m : inst->GetIndexData())
            if (!m.disabled && out.size() < kMaxModsPerItem) out.push_back(m.objectID);
    return out;
}

std::vector<EquippedItem> gearOf(RE::Actor* actor) {
    auto items = looks::readEquipment(actor).items;
    if (auto parts = partsOf(actor); !parts.empty()) items.push_back({kActorPartsForm, std::move(parts)});
    for (auto& it : items) std::sort(it.mods.begin(), it.mods.end());
    std::sort(items.begin(), items.end(),
              [](const EquippedItem& a, const EquippedItem& b) { return a.form != b.form ? a.form < b.form : a.mods < b.mods; });
    return items;
}
bool isDown(const RE::Actor* a) { return a->lifeState == 7 || a->lifeState == 8; }

RE::Actor* loadedActor(std::uint32_t refForm, const char** why = nullptr) {
    auto* form = RE::TESForm::GetFormByID(refForm);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    const char* reason = nullptr;
    if (!form) reason = "no such reference in our game";
    else if (!actor) reason = "that id is not an actor in our game";
    else if (actor->IsDisabled()) reason = "it is disabled in our game";
    else if (!actor->parentCell || !actor->Get3D()) reason = "it is not loaded in our game (other area, or too far)";
    if (why) *why = reason;
    return reason ? nullptr : actor;
}

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    if (!npc) return "?";
    const auto name = RE::TESFullName::GetFullName(*npc);
    return name.empty() ? std::format("unnamed, record {:08X}", npc->GetFormID())
                        : std::format("{}, record {:08X}", name, npc->GetFormID());
}

// The record a copy of this actor can be placed from on another PC. An actor made from a
// leveled list has a record of its own that only exists in this game (FF id); the record
// it was made from is found through its template, or failing that its face link.
std::uint32_t placeableBase(RE::Actor* actor, const char** how = nullptr) {
    const RE::TESNPC* npc = actor ? actor->GetNPC() : nullptr;
    std::uint32_t face = 0;
    for (int depth = 0; npc && depth < 5; ++depth) {
        if (npc->GetFormID() < 0xFF000000u) {
            if (how) *how = depth ? "its template" : "its own record";
            return npc->GetFormID();
        }
        if (!face && npc->faceNPC && npc->faceNPC->GetFormID() < 0xFF000000u) face = npc->faceNPC->GetFormID();
        auto* tmpl = npc->baseTemplateForm;
        npc = tmpl ? tmpl->As<RE::TESNPC>() : nullptr;
    }
    if (how) *how = face ? "its face link" : "nothing";
    return face;
}

float healthOf(RE::Actor* actor) {
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
        const float maxHp = actor->GetPermanentActorValue(*avs->health);
        if (maxHp > 0.f) return std::clamp(actor->GetActorValue(*avs->health) / maxHp, 0.f, 1.f);
    }
    return 1.f;
}

float distance(const Vec3& a, const RE::NiPoint3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// ---------------------------------------------------------------------------------------
// Host

struct Sent {
    Vec3              pos, vel;
    clock::time_point at{};
    clock::time_point lastSent{};
    std::string       name;
    std::uint32_t     base = 0;
    bool              deadLogged = false;
    clock::time_point deadSince{};   // first seen dead after its animation stopped
    bool              companion = false;
    clock::time_point companionAt{};  // when that was last looked at
    std::uint32_t     seat = 0;       // the furniture it is in, as last told to the guests
    // What it wears and holds, as last told to the guests (NpcGear).
    std::vector<EquippedItem> gear;
    clock::time_point gearLookAt{}, gearToldAt{};
    bool              gearTold = false;
    // Thrown skywards by the game's physics and held on the ground (wp/fling.h).
    fling::Watch      fling;
    clock::time_point flingAt{};
    float             flingHealth = 0.f;  // its health when it was caught
    int               flingPuts = 0;
    bool              routine = false;    // in the routine tier: read a few times a second only
};
std::unordered_map<std::uint32_t, Sent> g_sent;  // by reference id
int g_flingCaught = 0, g_flingLogs = 0;
std::uint64_t g_flingPuts = 0;
clock::time_point g_hostReadAt{};  // host: when its actors were last read (sampleHost)
std::uint64_t     g_gearTold = 0;
// Every actor the host's game has seen dead this session, by reference id. Those near a
// player are told again in a short burst now and then (INI npc_dead_resend): a guest who was
// on a loading screen or in another area when it died, or whose game refused the kill, hears
// it again, and its copy dies there too (Dec 21 test: a raider the host killed stood up again
// on the guest's screen and fought on).
struct Fallen {
    std::uint32_t     base = 0;
    clock::time_point burstAt{};
    bool              inRange = false;
};
std::unordered_map<std::uint32_t, Fallen> g_fallen;
clock::time_point g_hostSummaryAt{};
int               g_hostRuntime = 0, g_hostFar = 0;
std::size_t       g_routineNow = 0;  // how many of g_sent are in the routine tier

void sampleGraph(RE::Actor* actor, const std::vector<anim_drive::Var>& vars, ActorState& s) {
    s.animCount = static_cast<std::uint8_t>((std::min)(vars.size(), static_cast<std::size_t>(kMaxAnimFloats)));
    for (std::size_t i = 0; i < s.animCount; ++i) {
        float v = 0.f;
        if (vars[i].isInt) {
            std::int32_t n = 0;
            if (actor->GetGraphVariableImplInt(vars[i].name, n)) v = static_cast<float>(n);
            s.animStepped |= std::uint64_t{1} << i;
        } else {
            actor->GetGraphVariableImplFloat(vars[i].name, v);
        }
        s.anim[i] = v;
    }
}

// One of the host's companions: Dogmeat or a follower, now or before (INI companion_factions,
// companion_refs). Guests can't talk to it or command it.
bool isCompanion(RE::Actor* actor, std::uint32_t refForm) {
    if (std::find(g_companionRefs.begin(), g_companionRefs.end(), refForm) != g_companionRefs.end()) return true;
    if (!g_companionFactionsLooked) {
        g_companionFactionsLooked = true;
        std::string found, missing;
        for (const auto& name : g_companionFactionNames) {
            if (auto* f = RE::TESForm::GetFormByEditorID<RE::TESFaction>(RE::BSFixedString(name.c_str()))) {
                g_companionFactions.push_back(f);
                found += std::format(" {} ({:08X})", name, f->GetFormID());
            } else {
                missing += " " + name;
            }
        }
        LOG_I(Sync, "npcs: the host's companions are the references{} and members of:{}{}",
              [] {
                  std::string r;
                  for (const auto id : g_companionRefs) r += std::format(" {:08X}", id);
                  return r.empty() ? std::string(" (none)") : r;
              }(),
              found.empty() ? std::string(" (no faction found)") : found,
              missing.empty() ? std::string() : std::format("; NOT found by editor id:{}", missing));
    }
    for (const auto* f : g_companionFactions)
        if (actor->IsInFaction(f)) return true;
    return false;
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncNpcs;
    g_legendarySwap = s.syncLegendary && s.legendarySwap;
    g_every = std::clamp(s.npcEvery, 1, 30);
    g_range = std::clamp(s.npcRangeMeters, 5.f, 150.f) * kUnitsPerMeter;
    g_max = static_cast<std::size_t>(std::clamp(s.npcMax, 1, 80));
    g_place = s.npcPlace;
    g_hold = s.npcHold != "none";
    g_events = s.npcEvents;
    g_furniture = s.npcFurniture;
    g_anim = s.animSync;
    g_health = s.npcHealth;
    g_deaths = s.npcDeaths;
    g_damage = s.npcDamage;
    g_playerDamage = s.playerDamage;
    g_spawned = s.npcSpawned;
    g_gearOn = s.npcGear;
    g_robotParts = s.robotParts;
    g_suppress = s.npcSuppressLocal;
    g_restrain = s.npcRestrain;
    g_flingGuard = s.npcFlingGuard;
    g_cleanup = s.npcCleanup;
    g_bodies = s.npcBodies;
    g_companionTalk = s.companionTalk;
    g_gaitFix = s.npcGaitFix;
    g_deadResend = std::clamp(s.npcDeadResend, 0, 600);
    g_nativeKill = s.npcNativeKill;
    g_raise = s.npcRaise;
    g_fetch = s.npcFetch;
    g_suppressAfter = std::clamp(s.npcSuppressAfter, 0, 30);
    g_routineRange = s.npcRoutineRangeMeters > 0.f ? std::clamp(s.npcRoutineRangeMeters, 20.f, 400.f) * kUnitsPerMeter : 0.f;
    g_routineMax = static_cast<std::size_t>(std::clamp(s.npcRoutineMax, 0, 64));
    g_routineMs = std::clamp(s.npcRoutineMs, 50, 2000);
    main_thread::post([names = s.companionFactions, refs = s.companionRefs] {
        g_companionFactionNames = names;
        g_companionRefs = refs;
        g_companionFactions.clear();
        g_companionFactionsLooked = false;
    });
    g_stateEvery = (std::max)(1, s.standinStateEvery);
    {
        std::vector<anim_drive::Var> vars;
        for (const auto& n : s.animFloats)
            if (vars.size() < static_cast<std::size_t>(kMaxAnimFloats)) vars.push_back(anim_drive::parseVar(n));
        std::scoped_lock lock(g_varsMtx);
        g_vars = std::move(vars);
    }
    static bool framed = false;
    if (!framed) {
        framed = true;
        main_thread::everyFrame([] { frame(); });
        LOG_I(Sync, "npcs: sync_npcs {}, range {:.0f} m, at most {}, read every {} ticks, npc_place {}, npc_hold {}, "
                    "npc_events {}",
              s.syncNpcs, g_range.load() / kUnitsPerMeter, g_max.load(), g_every.load(), g_place.load(),
              g_hold.load() ? "events" : "none", g_events.load());
        LOG_I(Sync, "npcs: npc_health {}, npc_deaths {}, npc_damage {}, player_damage {}, npc_spawned {}, npc_suppress_local {}, "
                    "npc_restrain {}, npc_cleanup {}, npc_gear {}, npc_fling_guard {}",
              g_health.load(), g_deaths.load(), g_damage.load(), g_playerDamage.load(), g_spawned.load(), g_suppress.load(),
              g_restrain.load(), g_cleanup.load(), g_gearOn.load(), g_flingGuard.load());
    }
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }
int  every() { return g_every.load(std::memory_order_relaxed); }

// Furniture (npc_furniture). Nick, Dec 22: "We need to sync NPC chairs and any other
// things they may use animations on". The furniture's own animations (sit, lie down, lean,
// work at a bench, stand guard at a post) can't be sent as animation events: they only
// play on an actor the game has put into the furniture, and a bare 'sitStartFromStand'
// crashed a guest's game (wp/anim_filter.h). So the host says which piece of furniture
// each actor is in (ActorState::furniture, as for players), and a guest puts its own copy
// into its own copy of that furniture through the game (Actor.SnapIntoInteraction), which
// then plays the right animation. When the host's gets up, ours is taken out
// (ObjectReference.MoveTo onto itself) and follows the host's movement again.
int sitState(RE::Actor* actor) { return static_cast<int>(actor->DoGetSitSleepState()); }

// The furniture the game has this actor in; null when none or not known.
RE::TESObjectREFR* occupiedBy(RE::Actor* actor) {
    static const bool known = [] {
        const auto id = RE::ID::AIProcess::GetOccupiedFurniture;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok)
            LOG_W(Sync, "npcs: the Address Library has no 'occupied furniture' (id {}); NPCs at furniture are not shared",
                  id.id());
        return ok;
    }();
    if (!known || !actor || !actor->currentProcess) return nullptr;
    const auto ref = actor->currentProcess->GetOccupiedFurniture().get();
    return ref.get();  // still referenced by its cell
}

// Host: what this actor sits, lies, leans or works in right now. Only once it is at the
// furniture (its animation starting, or in it): on its way there it still walks, and on
// its way out the guests' copies should get up too.
furniture::Seat seatOf(RE::Actor* actor) {
    if (!g_furniture) return {};
    const int state = sitState(actor);
    if (state != 2 && state != 3 && state != 6 && state != 7) return {};
    auto* ref = occupiedBy(actor);
    if (!ref || !furniture::isSeat(ref)) return {};
    const auto* base = ref->GetObjectReference();
    return {ref->GetFormID(), base ? base->GetFormID() : 0u};
}

// Guest: our own copy of the furniture the host's actor is in. The same reference when
// our game has it; one the host's game created (built in a settlement) is found by its
// record near where the host's actor is.
RE::TESObjectREFR* ourSeat(std::uint32_t id, std::uint32_t base, const Vec3& near) {
    if (!id) return nullptr;
    if (id < 0xFF000000u) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (!ref || ref->IsDeleted() || ref->IsDisabled() || !furniture::isSeat(ref)) return nullptr;
        const auto* b = ref->GetObjectReference();
        return b && (!base || b->GetFormID() == base) ? ref : nullptr;
    }
    auto* found = furniture::findOurs(id, base, near);
    return found && furniture::isSeat(found) ? found : nullptr;
}

// Host: an actor the game's physics threw skywards is held where it last stood (wp/fling.h).
// Dec 22 test: the Concord Deathclaw walked over two raiders it had killed, shot 36 m up in
// under a second in the host's game, and died of the fall. `p` is where the game has it at
// this read; when it is put back, `p` is where we put it, so the guests never see it fly.
static void guardFling(RE::Actor* actor, std::uint32_t id, Sent& sent, RE::NiPoint3& p, clock::time_point now) {
    const float dt = std::chrono::duration<float>(now - sent.at).count();
    const bool dead = isDead(actor);
    const bool eligible = !dead && !isDown(actor) && sitState(actor) == 0;
    const bool was = sent.fling.holding();
    const auto r = sent.fling.step({p.x, p.y, p.z}, dt, eligible);
    auto* avs = RE::ActorValue::GetSingleton();
    const float health = avs && avs->health ? actor->GetActorValue(*avs->health) : 0.f;
    if (r.put) {
        actor->SetPosition(RE::NiPoint3(r.putAt.x, r.putAt.y, r.putAt.z), true);
        ++sent.flingPuts;
        ++g_flingPuts;
    }
    switch (r.action) {
    case fling::Action::Caught:
        ++g_flingCaught;
        sent.flingAt = now;
        sent.flingHealth = health;
        sent.flingPuts = 1;
        LOG_W(Sync, "npcs: {:08X} ({}) was thrown skywards by the game's physics: rising {:.0f} units a second, already "
                    "{:.1f} m above ({:.0f}, {:.0f}, {:.0f}) where it stood; held there until it stops rising, so it has "
                    "nothing to fall from (npc_fling_guard; health {:.0f})",
              id, sent.name, r.upSpeed, r.rise / kUnitsPerMeter, r.putAt.x, r.putAt.y, r.putAt.z, health);
        break;
    case fling::Action::Hold:
        if (r.put && g_flingLogs < 400 && sent.flingPuts % 30 == 0) {
            ++g_flingLogs;
            LOG_D(Sync, "npcs: {:08X} ({}) still thrown upwards ({:.0f} units a second); put back {} times so far", id,
                  sent.name, r.upSpeed, sent.flingPuts);
        }
        break;
    case fling::Action::Released:
    case fling::Action::GaveUp: {
        if (!was) break;
        const float held = std::chrono::duration<float>(now - sent.flingAt).count();
        if (dead)
            LOG_W(Sync, "npcs: {:08X} ({}) DIED while held on the ground after being thrown ({:.1f} s, put back {} times; "
                        "health was {:.0f})",
                  id, sent.name, held, sent.flingPuts, sent.flingHealth);
        else if (r.action == fling::Action::GaveUp)
            LOG_W(Sync, "npcs: {:08X} ({}) was still rising after {:.1f} s of being held (put back {} times); left to the "
                        "game again (health {:.0f}, was {:.0f})",
                  id, sent.name, held, sent.flingPuts, health, sent.flingHealth);
        else
            LOG_I(Sync, "npcs: {:08X} ({}) no longer rises; let go after {:.1f} s on the ground (put back {} times; health "
                        "{:.0f}, was {:.0f} when it was thrown)",
                  id, sent.name, held, sent.flingPuts, health, sent.flingHealth);
        break;
    }
    default:
        break;
    }
    if (r.put) {
        p = RE::NiPoint3(r.putAt.x, r.putAt.y, r.putAt.z);
        sent.pos = r.putAt;  // no speed from the way back down
        sent.vel = {};
    }
}

std::vector<Sample> sampleHost(Tick tick) {
    std::vector<Sample> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!enabled() || !player || !player->parentCell) return out;
    // Asked 60 times a second, but the game only moves when a frame runs: a second read
    // in the same frame has nothing new to say.
    static unsigned long long lastFrame = 0;
    if (main_thread::frameNumber() == lastFrame) return out;
    lastFrame = main_thread::frameNumber();
    const auto here = player->GetPosition();
    const auto now = clock::now();
    // Our game stood still (a menu that pauses, a long hitch): no actor's animation ran, so
    // none looks alive on the first frames after it. That time does not count against them,
    // or every actor would be dropped and handed back to the guests' own games mid-fight.
    if (g_hostReadAt != clock::time_point{} && now - g_hostReadAt > std::chrono::milliseconds(500)) {
        const auto stood = now - g_hostReadAt;
        for (auto& [id, sent] : g_sent) {
            sent.lastSent += stood;
            if (sent.deadSince != clock::time_point{}) sent.deadSince += stood;
        }
    }
    g_hostReadAt = now;
    std::vector<anim_drive::Var> vars;
    if (g_anim) {
        std::scoped_lock lock(g_varsMtx);
        vars = g_vars;
    }

    struct Candidate {
        RE::Actor*    actor;
        std::uint32_t id;
        float         score;  // distance, a little shorter for actors already being sent
        bool          routine = false;
    };
    // Around every player, not only the host's own character: a guest who walks ahead
    // into an ambush the host's game started for them (triggers.h) must get its creatures
    // even when the host stands further back than npc_range.
    std::vector<Vec3> centers{{here.x, here.y, here.z}};
    for (const auto& s : Puppets::get().standIns()) {
        const auto p = s.actor->GetPosition();
        centers.push_back({p.x, p.y, p.z});
    }
    std::vector<Candidate> found, calm;
    int runtime = 0, tooFar = 0;
    const float routineRange = g_routineRange.load();
    const std::size_t routineMax = routineRange > 0.f ? g_routineMax.load() : 0;
    for (const auto id : anim_drive::liveActors(1500)) {
        auto* actor = loadedActor(id);
        if (!actor || actor == player || anim_drive::standInBaseOf(actor)) continue;
        // A steward's game also shows other games' actors (the host's, at the edge of its
        // range): those are theirs to tell.
        if (g_mirroredRefs.count(id)) continue;
        const auto p = actor->GetPosition();
        float d = distance(centers[0], p);
        for (std::size_t i = 1; i < centers.size(); ++i) d = (std::min)(d, distance(centers[i], p));
        if (d > g_range.load()) {
            // Too far for the full rate, but loaded and going about its day: the routine tier.
            if (routineMax && d <= routineRange && id < 0xFF000000u && !isDead(actor)) calm.push_back({actor, id, d, true});
            else ++tooFar;
            continue;
        }
        // Created while playing: this id means another actor, or nothing, on a guest's PC,
        // so the guest places a copy from the record it was made from (npc_spawned).
        if (id >= 0xFF000000u && (!g_spawned || !placeableBase(actor))) {
            ++runtime;
            continue;
        }
        found.push_back({actor, id, g_sent.count(id) ? d * 0.8f : d});
    }
    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    const std::size_t limit = g_max.load();
    const float range = g_range.load();
    std::size_t over = found.size() > limit ? found.size() - limit : 0;
    if (over && routineMax) {
        // Over the limit of the full rate: the rest joins the routine tier, nearest first.
        for (std::size_t i = limit; i < found.size(); ++i)
            if (found[i].id < 0xFF000000u && !isDead(found[i].actor)) calm.push_back({found[i].actor, found[i].id, found[i].score, true});
    }
    if (over) found.resize(limit);
    if (!calm.empty()) {
        std::sort(calm.begin(), calm.end(), [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
        if (calm.size() > routineMax) {
            tooFar += static_cast<int>(calm.size() - routineMax);
            calm.resize(routineMax);
        }
        over = over > calm.size() ? over - calm.size() : 0;
    }
    g_routineNow = calm.size();
    found.insert(found.end(), calm.begin(), calm.end());
    g_hostRuntime = runtime;
    g_hostFar = tooFar;

    std::string added, dropped;
    std::unordered_set<std::uint32_t> ids;
    for (const auto& c : found) {
        ids.insert(c.id);
        auto* actor = c.actor;
        const bool isNew = !g_sent.count(c.id);
        auto& sent = g_sent[c.id];
        // The routine tier is read a few times a second; in between it stays ours.
        if (c.routine && !isNew && sent.routine && now - sent.at < std::chrono::milliseconds(g_routineMs.load())) {
            sent.lastSent = now;
            continue;
        }
        sent.routine = c.routine;
        auto p = actor->GetPosition();
        if (!isNew && g_flingGuard) guardFling(actor, c.id, sent, p, now);
        Sample smp;
        smp.refForm = c.id;
        const char* how = "";
        smp.baseForm = placeableBase(actor, &how);
        auto& s = smp.state;
        s.tick = tick;
        s.pos = {p.x, p.y, p.z};
        s.yaw = actor->data.angle.z;
        if (isNew) {
            sent.name = nameOf(actor);
            sent.base = smp.baseForm;
            added += std::format(" {:08X} ({}{})", c.id, sent.name,
                                 c.id >= 0xFF000000u ? std::format("; created while playing, guests place {:08X} found by {}",
                                                                   smp.baseForm, how)
                                                     : std::string());
        } else {
            const float dt = std::chrono::duration<float>(now - sent.at).count();
            const Vec3 step = s.pos - sent.pos;
            const float moved = std::sqrt(step.x * step.x + step.y * step.y + step.z * step.z);
            if (moved > SnapshotBuffer::kSnapDistance) {
                s.flags |= ActorFlags::kTeleported;
                sent.vel = {};
            } else if (dt >= 0.004f && dt < 0.5f) {
                // Smoothed a little: one frame's step alone is a noisy speed at 60 reads a second.
                const Vec3 v = step * (1.f / dt);
                sent.vel = sent.vel * 0.5f + v * 0.5f;
            } else if (dt >= 0.5f) {
                sent.vel = {};
            }
        }
        s.vel = sent.vel;
        sent.pos = s.pos;
        sent.at = now;
        sent.lastSent = now;
        const float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);
        s.locomotion = speed < 15.f ? 0 : speed < 160.f ? 1 : speed < 420.f ? 2 : 3;
        if (actor->IsSneaking()) s.flags |= ActorFlags::kSneaking;
        if (actor->GetWeaponMagicDrawn()) s.flags |= ActorFlags::kWeaponDrawn;
        if (isDead(actor)) s.flags |= ActorFlags::kDead;
        if ((s.flags & ActorFlags::kDead) && xp::partyKill(c.id)) s.flags |= ActorFlags::kPartyKill;
        if (isDown(actor)) s.flags |= ActorFlags::kDowned;
        // Who follows whom changes rarely: looked at again every two seconds.
        if (isNew || now - sent.companionAt > std::chrono::seconds(2)) {
            const bool was = sent.companion;
            sent.companion = isCompanion(actor, c.id);
            sent.companionAt = now;
            if (sent.companion != was || (isNew && sent.companion))
                LOG_I(Sync, "npcs: {:08X} ({}) is {} one of our companions{}", c.id, sent.name,
                      sent.companion ? "now" : "no longer",
                      sent.companion ? "; guests can't talk to it (guest_companion_talk = 0)" : "");
        }
        if (sent.companion) s.flags |= ActorFlags::kCompanion;
        s.health = (s.flags & ActorFlags::kDead) ? 0.f : healthOf(actor);
        if (!(s.flags & (ActorFlags::kDead | ActorFlags::kDowned))) {
            const auto seat = seatOf(actor);
            s.furniture = seat.ref;
            s.furnitureBase = seat.base;
            if (seat.ref != sent.seat) {
                if (seat.ref) {
                    ++g_seatsTold;
                    LOG_I(Sync, "npcs: {:08X} ({}) is in furniture {:08X} (record {:08X}, sit state {}); guests put theirs "
                                "into it",
                          c.id, sent.name, seat.ref, seat.base, sitState(actor));
                } else {
                    LOG_I(Sync, "npcs: {:08X} ({}) left furniture {:08X} (sit state {}); guests take theirs out", c.id,
                          sent.name, sent.seat, sitState(actor));
                }
                sent.seat = seat.ref;
            }
        }
        if (g_anim) sampleGraph(actor, vars, s);
        if (s.flags & ActorFlags::kDead) g_fallen.try_emplace(c.id).first->second.base = smp.baseForm;
        if ((s.flags & ActorFlags::kDead) && !sent.deadLogged) {
            sent.deadLogged = true;
            LOG_I(Sync, "npcs: {:08X} ({}) is dead in our game", c.id, sent.name);
            objects::bodyFell(c.id);  // how it falls is told from this frame on
            containers::noteDeath(c.id);  // and what it holds
        }
        LOG_T(Sync, "npc {:08X} tick {} pos ({:.0f}, {:.0f}, {:.0f}) yaw {:.2f} speed {:.0f} flags {:02X} hp {:.2f}",
              c.id, tick, s.pos.x, s.pos.y, s.pos.z, s.yaw, speed, s.flags, s.health);
        // What it wears and holds (each PC rolls a leveled raider's gun and armour itself):
        // looked at once a second, told when it changed and every 8 s again.
        if (g_gearOn && !(s.flags & ActorFlags::kDead) && now - sent.gearLookAt > std::chrono::seconds(1)) {
            sent.gearLookAt = now;
            auto items = gearOf(actor);
            if (!sent.gearTold || items != sent.gear || now - sent.gearToldAt > std::chrono::seconds(8)) {
                if (sent.gearTold && items != sent.gear)
                    LOG_I(Sync, "npcs: {:08X} ({}) now wears and holds {} things; telling the guests", c.id, sent.name,
                          items.size());
                sent.gear = items;
                sent.gearTold = true;
                sent.gearToldAt = now;
                smp.gear = std::move(items);
                ++g_gearTold;
            }
        }
        out.push_back(std::move(smp));
    }
    // An actor whose animation stopped because it died: guests must still hear that it is
    // dead, and where its body comes to lie, so it is sent for six more seconds with the
    // dead flag.
    for (auto& [id, sent] : g_sent) {
        if (ids.count(id)) continue;
        auto* actor = loadedActor(id);
        if (!actor || !isDead(actor)) continue;
        if (sent.deadSince == clock::time_point{}) sent.deadSince = now;
        if (now - sent.deadSince > std::chrono::seconds(6)) continue;
        g_fallen.try_emplace(id).first->second.base = sent.base;
        if (!sent.deadLogged) {
            sent.deadLogged = true;
            LOG_I(Sync, "npcs: {:08X} ({}) is dead in our game", id, sent.name);
            objects::bodyFell(id);
            containers::noteDeath(id);
        }
        const auto p = actor->GetPosition();
        Sample smp;
        smp.refForm = id;
        smp.baseForm = sent.base;
        smp.state.tick = tick;
        smp.state.pos = {p.x, p.y, p.z};
        smp.state.yaw = actor->data.angle.z;
        smp.state.flags = ActorFlags::kDead;
        if (xp::partyKill(id)) smp.state.flags |= ActorFlags::kPartyKill;
        smp.state.health = 0.f;
        sent.lastSent = now;
        out.push_back(std::move(smp));
    }
    // Bodies told again (see g_fallen): each one near a player for 1.5 s, when it comes near
    // and then every npc_dead_resend seconds.
    if (const int resendEvery = g_deadResend.load(); resendEvery > 0 && !g_fallen.empty()) {
        std::unordered_set<std::uint32_t> inOut;
        for (const auto& smp : out) inOut.insert(smp.refForm);
        int resent = 0;
        for (auto& [id, f] : g_fallen) {
            if (inOut.count(id)) continue;
            auto* actor = loadedActor(id);
            if (!actor || !isDead(actor)) {
                f.inRange = false;
                continue;
            }
            const auto p = actor->GetPosition();
            float d = distance(centers[0], p);
            for (std::size_t i = 1; i < centers.size(); ++i) d = (std::min)(d, distance(centers[i], p));
            if (d > range) {
                f.inRange = false;
                continue;
            }
            if (!f.inRange || now - f.burstAt > std::chrono::seconds(resendEvery)) f.burstAt = now;
            f.inRange = true;
            if (now - f.burstAt > std::chrono::milliseconds(1500) || resent >= 32) continue;
            ++resent;
            Sample smp;
            smp.refForm = id;
            smp.baseForm = f.base;
            smp.state.tick = tick;
            smp.state.pos = {p.x, p.y, p.z};
            smp.state.yaw = actor->data.angle.z;
            smp.state.flags = ActorFlags::kDead;
            if (xp::partyKill(id)) smp.state.flags |= ActorFlags::kPartyKill;
            smp.state.health = 0.f;
            out.push_back(std::move(smp));
        }
    }
    for (auto it = g_sent.begin(); it != g_sent.end();) {
        if (!ids.count(it->first) && now - it->second.lastSent > std::chrono::seconds(2)) {
            dropped += std::format(" {:08X} ({})", it->first, it->second.name);
            it = g_sent.erase(it);
        } else {
            ++it;
        }
    }
    if (!added.empty() || !dropped.empty()) {
        std::vector<std::uint32_t> tapped;
        tapped.reserve(g_sent.size());
        for (const auto& [id, sent] : g_sent) tapped.push_back(id);
        anim_drive::setTapped(tapped);
        LOG_I(Sync, "npcs: sending {} of the host's actors to guests now{}{}{}{}", g_sent.size(),
              added.empty() ? "" : "; new:", added, dropped.empty() ? "" : "; no longer near:", dropped);
    }
    if (now - g_hostSummaryAt > std::chrono::seconds(10)) {
        g_hostSummaryAt = now;
        auto line = std::format("npcs (host): sending {} actors within {:.0f} m of any player", g_sent.size(),
                                range / kUnitsPerMeter);
        if (g_routineNow)
            line += std::format("; {} of them are further off or over the limit of {} and told {} times a second (their daily "
                                "routines)",
                                g_routineNow, limit, 1000 / (std::max)(g_routineMs.load(), 1));
        if (over) line += std::format("; {} more are near but over the limit of {}", over, limit);
        if (g_flingCaught)
            line += std::format("; {} thrown skywards by physics and held on the ground (put back {} times)", g_flingCaught,
                                g_flingPuts);
        if (runtime)
            line += std::format("; {} actors created while playing are near and NOT sent (npc_spawned = 0, or no "
                                "record to place them from)", runtime);
        LOG_D(Sync, "{}", line);
        publishDebug({line});
    }
    return out;
}

void stopHost() {
    g_fallen.clear();
    g_hostReadAt = {};
    if (g_sent.empty()) return;
    LOG_I(Sync, "npcs: no longer sending the host's actors ({} were being sent)", g_sent.size());
    g_sent.clear();
    anim_drive::setTapped({});
    publishDebug({});
}

// ---------------------------------------------------------------------------------------
// Guest

namespace {

// Guest: what the host says each of its actors wears and holds, by net id (may come before
// we have the actor), and whether it changed since our copy was last dressed.
struct WantGear {
    std::vector<EquippedItem> items;
    std::uint32_t             revision = 0;
};
std::unordered_map<NetId, WantGear> g_wantGear;
std::uint64_t g_gearDressed = 0, g_gearPieces = 0;
int           g_gearLogs = 0;

struct Mirror {
    std::uint32_t     refForm = 0, baseForm = 0;
    std::string       name;
    ActorState        target;
    clock::time_point targetAt{};
    bool              haveTarget = false;
    bool              seen = false;          // in the host's list this round
    bool              met = false;           // our copy was found at least once
    RE::Actor*        driven = nullptr;      // handed to anim_drive (kept to release it)
    const char*       missingWhy = nullptr;  // last reason our copy could not be used
    bool              hostDead = false, deadLogged = false, ownDeadLogged = false;
    bool              partyKill = false;  // the host says one of the party killed it (kill XP for us too)
    bool              ownDeathReported = false;
    // The host's game sent it a death animation: dead there, whatever the smoothed state says
    // for the next moment.
    clock::time_point deathHeardAt{};
    // The host's game sent it a ragdoll while ours lives: a death (the dead flag follows
    // within a few frames) or a knock-down (played here if no death follows).
    std::string       heldRagdoll;
    clock::time_point heldRagdollAt{};
    bool              ownFallPlayed = false;
    // Dead in our game while the host's lives: brought back to life (npc_raise).
    clock::time_point ownDeadAt{}, raiseAt{};
    int               raiseTries = 0;
    bool              raiseGaveUp = false;
    bool              haveHealth = false;
    float             lastSetHealth = 1.f;   // our copy's health fraction after our last look at it
    float             ownPending = 0.f;      // our own hits the host has not answered yet (fraction)
    float             hostAtHit = 1.f;       // the host's health when the first of those hits left
    clock::time_point ownPendingAt{};
    int               hitsSent = 0, hitLogs = 0, ignoredLogs = 0, healthWrites = 0;
    // Which of our game's references shows it: the same id as on the host, or (an actor
    // the host's game created while playing) a copy we placed. 0 = none yet.
    bool              decided = false;
    std::uint32_t     localRef = 0;
    std::uint32_t     placed = 0;
    bool              placePending = false, placeLogged = false;
    int               placeTries = 0;
    clock::time_point placeAt{};
    bool              restrained = false;
    bool              waking = false;        // just after one of the host's trigger boxes ran here
    int               enableTries = 0;       // our own game still had it switched off (an ambush not started here)
    clock::time_point enableAt{};
    int               fetchTries = 0;        // our own game has it somewhere else (an encounter not started here)
    clock::time_point fetchAt{};
    int               weaponTicks = 0, weaponTries = 0;
    // Dressed as the host's (NpcGear): tries for the host's current list, last look.
    int               gearTries = 0;
    std::uint32_t     gearRev = 0;
    clock::time_point gearAt{}, gearTryAt{};
    bool              gearMatched = false;
    int               events = 0, eventsTaken = 0, eventLogs = 0, eventsHeld = 0;
    // Furniture (npc_furniture). seatRef: our reference our copy is in or being put into.
    // seatGaveUp / seatMissing: the host's reference we could not do it for (logged once).
    std::uint32_t     seatRef = 0, seatGaveUp = 0, seatMissing = 0;
    int               seatTries = 0;
    bool              seatFresh = false;     // put in, not yet seen sitting
    clock::time_point seatWaitUntil{}, seatCheckAt{};
    // Walk changes (npc_gait_fix). wantGait: the host's last one (MoveStart, ToTrotForward,
    // MoveStop ...); ourGait: the last one our copy took ("" = standing, after a reset).
    // While they differ, wantGait is sent again every frame until our graph takes it.
    std::string       wantGait, ourGait;
    clock::time_point wantSince{}, gaitLogAt{};
    int               framesTried = 0;
    int               gaitCaught = 0, gaitMissed = 0, gaitLogs = 0;
    float             firstGap = 0.f;        // how far our copy was when we first took it over, meters
    float             worstGap = 0.f;        // worst distance found before a placement since the last state line
    clock::time_point stateAt{};
};
std::unordered_map<NetId, Mirror> g_mirrors;
clock::time_point g_guestSummaryAt{};
// Guest: which of our references shows which of the host's actors, kept after the host
// stops sending one (a body stays, and can be picked up and carried later: objects.h).
std::unordered_map<std::uint32_t, std::uint32_t> g_ourIdOfHost, g_hostIdOfOurs;
// Our own game's references that fill the same role in a random encounter as one of the
// host's (pair()): never hidden as "only our game has it".
std::unordered_set<std::uint32_t> g_paired;

clock::time_point g_ownAttackAt{};  // when our own character was last seen attacking

// Our own character is firing or swinging: a health loss on a copy right now is ours.
// Six seconds cover a grenade's fuse and a burning or bleeding target.
void noteOwnAttack(clock::time_point now) {
    const auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    if (static_cast<unsigned>(player->gunState) == 8u || static_cast<unsigned>(player->meleeAttackState) != 0u)
        g_ownAttackAt = now;
}
// The shot hook also counts: a single shot (pipe pistol) is over before the weapon state
// above is ever seen as "firing" (fifth Steam test: the guest's hits were not sent).
bool ownAttackRecent(clock::time_point now) {
    if (shots::ownShotWithin(std::chrono::seconds(6))) return true;
    return g_ownAttackAt != clock::time_point{} && now - g_ownAttackAt < std::chrono::seconds(6);
}

void queueHit(NetId target, float fraction) {
    std::scoped_lock lock(g_hitMtx);
    if (g_hits.size() < 256) g_hits.push_back({target, fraction});
}

// The host's health on our copy, and our own damage on the way to the host.
//
// Our own hit takes health off our copy at once; the host's number only shows it a round trip
// later. Until the host's health has come down by what we sent (or 3 s have passed), our copy
// is held at "the host's health then, minus our hits", and never lifted back up: the first
// build put the old number back for a moment and a raider shot to 1% stood up at 6% again, and
// a kill shot was kept alive at 1% until the host's kill came back (Dec 21 test).
void syncHealth(RE::Actor* actor, Mirror& m, NetId id, float hostHealth, clock::time_point now) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    const float maxHp = actor->GetPermanentActorValue(*avs->health);
    if (maxHp <= 0.f) return;
    const float cur = actor->GetActorValue(*avs->health) / maxHp;
    if (m.haveHealth) {
        const float drop = m.lastSetHealth - cur;
        if (drop > 0.004f) {
            if (g_damage && ownAttackRecent(now)) {
                // A shot that leaves nothing is a kill: the host gets all that is left and a
                // little more, so a rounding there can't keep it standing.
                const bool lethal = cur <= 0.005f;
                queueHit(id, lethal ? m.lastSetHealth + 0.05f : drop);
                if (m.ownPending <= 0.f) m.hostAtHit = hostHealth;
                m.ownPending += drop;
                m.ownPendingAt = now;
                ++m.hitsSent;
                if (m.hitLogs++ < 20 || lethal)
                    LOG_D(Sync, "npc {:08X} ({}): lost {:.0f} health ({:.1f}% of {:.0f}) to us{}; sent to the host", m.refForm,
                          m.name, drop * maxHp, drop * 100.f, maxHp, lethal ? ", nothing left: a kill" : "");
            } else if (m.ignoredLogs++ < 6) {
                LOG_D(Sync, "npc {:08X} ({}): lost {:.0f} health in our game while we were not attacking; not sent "
                            "(the host's game decides)",
                      m.refForm, m.name, drop * maxHp);
            }
        }
    }
    float target = hostHealth;
    if (m.ownPending > 0.f) {
        const float expected = m.hostAtHit - m.ownPending;
        if (hostHealth <= expected + 0.015f || now - m.ownPendingAt > std::chrono::seconds(3)) m.ownPending = 0.f;
        else target = expected;
    }
    target = std::clamp(target, 0.01f, 1.f);
    float diff = target - cur;
    // Never lifted while our own hits are on their way, nor after our own shot left nothing.
    if (diff > 0.f && (m.ownPending > 0.f || (cur <= 0.005f && ownAttackRecent(now)))) diff = 0.f;
    if (std::abs(diff) > 0.012f) {
        if (diff > 0.f) {
            actor->RestoreActorValue(*avs->health, diff * maxHp);
        } else {
            const party_hits::RealDamage real;  // the host's health, also beside a grenade shown here
            actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, diff * maxHp);
        }
        const float after = actor->GetActorValue(*avs->health) / maxHp;
        if (m.healthWrites++ < 8)
            LOG_D(Sync, "npc {:08X} ({}): health {:.0f}% in our game, {:.0f}% on the host{}: set, now {:.0f}%", m.refForm,
                  m.name, cur * 100.f, hostHealth * 100.f,
                  m.ownPending > 0.f ? std::format(" ({:.0f}% of ours not there yet)", m.ownPending * 100.f) : std::string(),
                  after * 100.f);
        m.lastSetHealth = after;
    } else {
        m.lastSetHealth = cur;
    }
    m.haveHealth = true;
}

void letGo(Mirror& m) {
    if (!m.driven) return;
    anim_drive::setMirror(m.driven, false);
    anim_drive::release(m.driven);
    if (m.restrained) {
        m.restrained = false;
        auto* form = RE::TESForm::GetFormByID(m.localRef);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        if (actor && actor == m.driven) scriptRestrain(actor, false);
    }
    m.driven = nullptr;
}

constexpr int kSeatTries = 3;

// Guest, furniture (see seatOf). True while our copy is in furniture or being put in:
// then the game places and animates it, and nothing of ours may move it or send it events.
bool seat(RE::Actor* actor, Mirror& m, const ActorState& s, clock::time_point now) {
    if (!s.furniture) {
        m.seatGaveUp = 0;
        m.seatMissing = 0;
    }
    std::uint32_t want = 0;
    if (g_furniture && s.furniture && m.seatGaveUp != s.furniture) {
        if (auto* ours = ourSeat(s.furniture, s.furnitureBase, s.pos)) {
            want = ours->GetFormID();
        } else if (m.seatMissing != s.furniture) {
            m.seatMissing = s.furniture;
            LOG_D(Sync, "npc {:08X} ({}): the host's is in furniture {:08X} (record {:08X}), which our game doesn't have "
                        "here; ours stands where the host's is",
                  m.refForm, m.name, s.furniture, s.furnitureBase);
        }
    }
    if (now < m.seatWaitUntil) return m.seatRef != 0;
    if (want != m.seatRef && m.seatRef) {
        // The host's got up (or went to another piece). Moving an actor onto itself is the
        // one call known to get it out of furniture; then the host's movement is copied again.
        const int state = sitState(actor);
        const bool sent = state == 0 || scriptMoveTo(actor, actor);
        ++g_seatsOut;
        LOG_I(Sync, "npc {:08X} ({}): the host's left furniture; ours is taken out of {:08X} (sit state {}, {})", m.refForm,
              m.name, m.seatRef, state, state == 0 ? "already up" : sent ? "call sent" : "call NOT sent");
        m.seatRef = 0;
        m.seatFresh = false;
        m.seatTries = 0;
        m.seatWaitUntil = now + std::chrono::milliseconds(250);
        m.ourGait.clear();  // movement starts again from standing
        m.wantGait.clear();
        return false;
    }
    if (!want) {
        m.seatTries = 0;
        return false;
    }
    auto* form = RE::TESForm::GetFormByID(want);
    auto* target = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!target) return false;
    if (want != m.seatRef) {
        if (!actor->Get3D()) return false;
        if (furniture::own().ref == want) {
            m.seatGaveUp = s.furniture;
            LOG_I(Sync, "npc {:08X} ({}): the host's is in furniture {:08X}, which our own character is using here; ours "
                        "stands where the host's is",
                  m.refForm, m.name, want);
            return false;
        }
        // Nothing of ours drives or holds it while it is in: the game's own furniture
        // animation has to get through.
        letGo(m);
        const bool already = sitState(actor) != 0 && occupiedBy(actor) == target;
        const bool sent = already || scriptSnapInto(actor, target);
        ++m.seatTries;
        LOG_I(Sync, "npc {:08X} ({}): the host's is in furniture {:08X} (ours {:08X}); {} (try {})", m.refForm, m.name,
              s.furniture, want,
              already ? "our own game has ours in it already" : sent ? "putting ours into it: call sent"
                                                                     : "putting ours into it: call NOT sent",
              m.seatTries);
        m.seatRef = want;
        m.seatFresh = true;
        m.seatWaitUntil = now + std::chrono::seconds(2);
        m.seatCheckAt = {};
        return true;
    }
    // In, or should be: looked at when the call has had its time, and every two seconds after
    // (our own game's AI may get it up again).
    if (now >= m.seatCheckAt) {
        m.seatCheckAt = now + std::chrono::seconds(2);
        const int state = sitState(actor);
        const auto at = actor->GetPosition();
        const auto fp = target->GetPosition();
        const float meters = std::hypot(at.x - fp.x, at.y - fp.y) / kUnitsPerMeter;
        if (state != 0) {
            if (m.seatFresh) {
                m.seatFresh = false;
                ++g_seatsIn;
                LOG_I(Sync, "npc {:08X} ({}): ours is in furniture {:08X} (sit state {}, {:.1f} m from its centre)",
                      m.refForm, m.name, want, state, meters);
            }
        } else if (m.seatTries < kSeatTries) {
            LOG_W(Sync, "npc {:08X} ({}): ours is NOT in furniture {:08X} (sit state 0, {:.1f} m from it); trying again",
                  m.refForm, m.name, want, meters);
            m.seatRef = 0;  // the next update puts it in again
            return true;
        } else {
            ++g_seatsFailed;
            LOG_W(Sync, "npc {:08X} ({}): ours did NOT stay in furniture {:08X} after {} tries; it stands where the "
                        "host's is until the host's gets up",
                  m.refForm, m.name, want, m.seatTries);
            m.seatGaveUp = s.furniture;
            m.seatRef = 0;
            m.seatTries = 0;
            return false;
        }
    }
    return true;
}

// Copies we placed for actors the host's game created while playing (reference ids), and
// the actors only our own game created, which we hid for the session.
// Both by reference id, with the record the actor was made from.
std::unordered_map<std::uint32_t, std::uint32_t> g_placed, g_hidden;
// Our own actors switched off because the host's actor under the same id is of another kind
// (legendary there, plain here, or the other way round): a copy from the host's record is
// shown instead. A part of g_hidden; game thread.
std::unordered_set<std::uint32_t> g_swapped;
// The host's companions in our game: nobody here can talk to them or command them while the
// session lasts (BlockActivation), by reference id, with the record.
std::unordered_map<std::uint32_t, std::uint32_t> g_talkBlocked;
std::unordered_map<std::uint32_t, clock::time_point> g_localSeen;
clock::time_point g_suppressAt{};
std::unordered_set<std::uint32_t> g_keptOwn;  // actors only our game has that are help we called ourselves: never hidden

// A save made during a session keeps what we did to our own world: the copies we placed
// and the actors we hid. Both lists are written to a small file as they change, and after
// a later load the ones that turn up again are undone (npc_cleanup).
struct LeftOver {
    enum class Kind { Placed, Hidden, Talk };
    Kind          kind = Kind::Hidden;
    std::uint32_t ref = 0, base = 0;
};
const char* kindName(LeftOver::Kind k) {
    return k == LeftOver::Kind::Placed ? "placed" : k == LeftOver::Kind::Talk ? "talk" : "hidden";
}
std::vector<LeftOver> g_old;           // from the file; not met in a loaded game yet
std::atomic<int>      g_checkOldIn{0}; // frames until the file is looked at (set after a load)

std::filesystem::path leftOverFile() { return diag::logFolder() / "session-actors.txt"; }

void saveLeftOvers() {
    std::error_code ec;
    const auto path = leftOverFile();
    if (g_placed.empty() && g_hidden.empty() && g_talkBlocked.empty() && g_old.empty()) {
        std::filesystem::remove(path, ec);
        return;
    }
    std::ofstream out(path, std::ios::trunc);
    for (const auto& [ref, base] : g_placed) out << std::format("placed {:08X} {:08X}\n", ref, base);
    for (const auto& [ref, base] : g_hidden) out << std::format("hidden {:08X} {:08X}\n", ref, base);
    for (const auto& [ref, base] : g_talkBlocked) out << std::format("talk {:08X} {:08X}\n", ref, base);
    for (const auto& o : g_old) out << std::format("{} {:08X} {:08X}\n", kindName(o.kind), o.ref, o.base);
}

void checkLeftOvers() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) {
        g_checkOldIn = 60;  // not in the world yet: look again in a second
        return;
    }
    std::vector<LeftOver> list;
    {
        std::ifstream in(leftOverFile());
        std::string kind;
        std::uint32_t ref = 0, base = 0;
        while (in >> kind >> std::hex >> ref >> base)
            list.push_back({kind == "placed" ? LeftOver::Kind::Placed
                            : kind == "talk" ? LeftOver::Kind::Talk
                                             : LeftOver::Kind::Hidden,
                            ref, base});
    }
    if (list.empty()) return;
    if (!g_cleanup) {
        LOG_I(Sync, "npcs: {} actors are listed as changed by an earlier session; left as they are (npc_cleanup = 0)",
              list.size());
        return;
    }
    g_old.clear();
    int undone = 0;
    for (const auto& o : list) {
        if (g_placed.count(o.ref) || g_hidden.count(o.ref) || g_talkBlocked.count(o.ref)) continue;  // this session's own
        auto* form = RE::TESForm::GetFormByID(o.ref);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        // The id must still stand for the same kind of actor: another save can hold
        // something else under it.
        if (!actor || actor == player || placeableBase(actor) != o.base) {
            if (g_old.size() < 300) g_old.push_back(o);
            continue;
        }
        if (o.kind == LeftOver::Kind::Talk) {
            scriptBlockActivation(actor, false, false);
            ++undone;
            LOG_I(Sync, "npcs: {:08X} ({}) can be talked to again: an earlier session blocked it as the host's companion, "
                        "and the save kept that",
                  o.ref, nameOf(actor));
        } else if (o.kind == LeftOver::Kind::Placed) {
            if (!isDead(actor)) {
                scriptEnable(actor, false);
                scriptDelete(actor);
                ++undone;
                LOG_I(Sync, "npcs: removing {:08X} ({}): a copy an earlier session placed, kept by the save", o.ref,
                      nameOf(actor));
            }
        } else if (actor->IsDisabled()) {
            scriptEnable(actor, true);
            ++undone;
            LOG_I(Sync, "npcs: showing {:08X} ({}) again: an earlier session hid it, and the save kept it hidden", o.ref,
                  nameOf(actor));
        }
    }
    LOG_I(Sync, "npcs: {} actors were listed as changed by an earlier session; {} undone now, {} not in this game", list.size(),
          undone, g_old.size());
    saveLeftOvers();
}

void removeCopy(std::uint32_t ref, const char* why) {
    auto* form = RE::TESForm::GetFormByID(ref);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!actor) return;
    if (isDead(actor)) return;  // a body stays where it fell, with what it carries
    scriptEnable(actor, false);
    scriptDelete(actor);
    g_placed.erase(ref);
    saveLeftOvers();
    LOG_I(Sync, "npcs: our copy {:08X} removed ({})", ref, why);
}

void onPlaced(NetId id, std::uint32_t ref) {
    const auto it = g_mirrors.find(id);
    if (it == g_mirrors.end()) {
        if (ref) {
            g_placed[ref] = 0;
            removeCopy(ref, "the host stopped sending its actor before our copy was there");
        }
        return;
    }
    auto& m = it->second;
    m.placePending = false;
    if (!ref) {
        LOG_W(Sync, "npc {:08X} (net id {}): placing a copy from record {:08X} FAILED (try {})", m.refForm, id, m.baseForm,
              m.placeTries);
        return;
    }
    // Meanwhile our own game's actor of the same encounter role took its place (pair()).
    if (const auto known = g_ourIdOfHost.find(m.refForm); known != g_ourIdOfHost.end() && g_paired.count(known->second)) {
        g_placed[ref] = 0;
        removeCopy(ref, "our own game's actor of the same encounter role shows the host's");
        return;
    }
    m.placed = m.localRef = ref;
    g_placed[ref] = m.baseForm;
    saveLeftOvers();
    LOG_I(Sync, "npc {:08X} (net id {}): our copy is {:08X}, placed from record {:08X}", m.refForm, id, ref, m.baseForm);
}

// The host's companion (Dogmeat, a follower) can't be talked to or commanded on a guest's
// PC: its dialogue and orders belong to the host's game. Once blocked, it stays so until the
// session ends, also while the host is away from it.
// Our copy wears and holds what the host's does: once a second it is compared, and what
// differs is taken off (and out of its inventory, so its own roll is gone from its loot
// too) or put on with the host's parts. Three tries per list the host sends.
void dressLike(Mirror& m, NetId id, RE::Actor* actor, clock::time_point now) {
    const auto want = g_wantGear.find(id);
    if (want == g_wantGear.end() || now - m.gearAt < std::chrono::seconds(1)) return;
    m.gearAt = now;
    if (m.gearRev != want->second.revision) {
        m.gearRev = want->second.revision;
        m.gearTries = 0;
        m.gearMatched = false;
    }
    const auto& wanted = want->second.items;
    auto worn = gearOf(actor);
    // The host tells a robot's parts only when it has some to tell (robot_parts on, Automatron
    // loaded there): without them ours are not compared.
    if (std::none_of(wanted.begin(), wanted.end(), [](const EquippedItem& e) { return e.form == kActorPartsForm; }))
        std::erase_if(worn, [](const EquippedItem& e) { return e.form == kActorPartsForm; });
    if (worn == wanted) {
        if (!m.gearMatched && m.gearTries > 0 && g_gearLogs < 200) {
            ++g_gearLogs;
            LOG_I(Sync, "npc {:08X} ({}): wears and holds what the host's does ({} things)", m.localRef, m.name, wanted.size());
        }
        m.gearMatched = true;
        return;
    }
    // Three tries in a row, then again every 30 s (our game may dress it its own way again).
    if (m.gearTries >= 3 && now - m.gearTryAt < std::chrono::seconds(30)) return;
    if (m.gearTries >= 3) m.gearTries = 0;
    ++m.gearTries;
    m.gearTryAt = now;
    m.gearMatched = false;
    const auto has = [](const std::vector<EquippedItem>& list, const EquippedItem& it) {
        return std::find(list.begin(), list.end(), it) != list.end();
    };
    std::string off, on;
    // A robot's own parts: what the host's has and ours lacks is attached; only once
    // nothing is missing, what ours has beyond that is taken off (a new head replaces the
    // old one by itself). Both through the console, on our copy's reference.
    const auto partsIn = [](const std::vector<EquippedItem>& list) -> const std::vector<std::uint32_t>* {
        for (const auto& e : list)
            if (e.form == kActorPartsForm) return &e.mods;
        return nullptr;
    };
    if (const auto* hosts = partsIn(wanted)) {
        static const std::vector<std::uint32_t> kNone;
        const auto* ours = partsIn(worn);
        if (!ours) ours = &kNone;
        const auto target = std::format("\"{:08X}\"", actor->GetFormID());
        int attached = 0, removed = 0;
        for (const auto mod : *hosts)
            if (std::find(ours->begin(), ours->end(), mod) == ours->end() && RE::TESForm::GetFormByID(mod)) {
                intro_skip::runConsole(std::format("{}.amod {:08X}", target, mod));
                ++attached;
            }
        if (!attached)
            for (const auto mod : *ours)
                if (std::find(hosts->begin(), hosts->end(), mod) == hosts->end()) {
                    intro_skip::runConsole(std::format("{}.rmod {:08X}", target, mod));
                    ++removed;
                }
        if (attached || removed) {
            on += std::format(" robot parts: {} attached, {} taken off (host's has {}, ours had {})", attached, removed,
                              hosts->size(), ours->size());
            g_gearPieces += static_cast<std::uint64_t>(attached + removed);
        }
    }
    for (const auto& w : worn)
        if (w.form != kActorPartsForm && !has(wanted, w)) {
            takeOffItem(actor, w.form);
            off += std::format(" {:08X}", w.form);
            ++g_gearPieces;
        }
    for (const auto& w : wanted)
        if (w.form != kActorPartsForm && !has(worn, w)) {
            const bool ok = equipItemLike(actor, w);
            on += std::format(" {:08X}{}{}", w.form, w.mods.empty() ? "" : std::format(" ({} parts)", w.mods.size()),
                              ok ? "" : " REFUSED");
            ++g_gearPieces;
        }
    ++g_gearDressed;
    if (g_gearLogs < 200) {
        ++g_gearLogs;
        LOG_I(Sync, "npc {:08X} ({}): dressed as the host's (try {}): off{}; on{}", m.localRef, m.name, m.gearTries,
              off.empty() ? " nothing" : off, on.empty() ? " nothing" : on);
    }
}

void holdTalk(RE::Actor* actor, std::uint32_t ref, const std::string& name, bool companion) {
    if (!companion || g_companionTalk || g_talkBlocked.count(ref)) return;
    const bool sent = scriptBlockActivation(actor, true, true);
    if (!sent) {
        static int refusedLogs = 0;
        if (refusedLogs++ < 10)
            LOG_W(Sync, "npc {:08X} ({}): the host's companion; blocking talk to it was REFUSED", ref, name);
        return;
    }
    g_talkBlocked[ref] = placeableBase(actor);
    saveLeftOvers();
    LOG_I(Sync, "npc {:08X} ({}): the host's companion; nobody here can talk to it or command it for the session", ref,
          name);
}

// Events that start, stop or change a walk: MoveStart, MoveStop, ToWalkForward,
// ToTrotFastForward, ToRunForward ... (creatures' gaits; people's too).
bool isMoveEvent(const std::string& name) {
    const char* n = name.c_str();
    if (_stricmp(n, "MoveStart") == 0 || _stricmp(n, "MoveStop") == 0) return true;
    if (name.size() < 4 || _strnicmp(n, "To", 2) != 0) return false;
    for (const char* dir : {"Forward", "Backward", "Left", "Right"}) {
        const std::size_t len = std::strlen(dir);
        if (name.size() > len && _stricmp(n + name.size() - len, dir) == 0) return true;
    }
    return false;
}

// Graph values that tell whether our copy's legs walk: read back for the log.
std::string gaitValues(RE::Actor* actor) {
    static const RE::BSFixedString kSpeed("Speed"), kIdle("iSyncIdleLocomotion"), kState("iState"),
        kWalkRun("iSyncWalkRun");
    float speed = -1.f;
    std::int32_t idle = -1, state = -1, walkRun = -1;
    actor->GetGraphVariableImplFloat(kSpeed, speed);
    actor->GetGraphVariableImplInt(kIdle, idle);
    actor->GetGraphVariableImplInt(kState, state);
    actor->GetGraphVariableImplInt(kWalkRun, walkRun);
    return std::format("graph Speed {:.0f}, iSyncIdleLocomotion {}, iState {}, iSyncWalkRun {}, sit state {}", speed, idle,
                       state, walkRun, static_cast<int>(actor->DoGetSitSleepState()));
}

// Our copy follows the host's walk changes (Dogmeat, Dec 20). A dog's graph takes a gait
// change only at some moments of its step, so a host event replayed once is often refused
// (40% in the first test). The game itself keeps sending such a change until the graph
// takes it; so do we: every frame, for up to 3 s (frame()). Forcing the graph back to its
// default state to make it take one (the second build) made it worse: the reset stops the
// legs, and the copy slid in a standing pose.
bool isStop(const std::string& gait) { return _stricmp(gait.c_str(), "MoveStop") == 0; }

void chaseGait(RE::Actor* actor, Mirror& m, clock::time_point now) {
    if (m.wantGait.empty() || m.wantGait == m.ourGait) return;
    if (now - m.wantSince > std::chrono::seconds(3)) {
        ++m.gaitMissed;
        if (m.gaitLogs++ < 40)
            LOG_D(Sync, "npc {:08X} ({}): our copy did not take the host's '{}' in 3 s ({} frames; ours last took '{}'); {}",
                  m.refForm, m.name, m.wantGait, m.framesTried, m.ourGait, gaitValues(actor));
        m.ourGait = m.wantGait;  // stop sending; the next host change starts again
        return;
    }
    ++m.framesTried;
    anim_spy::Origin origin("the host's npc event");
    // From standing a walk change needs a MoveStart first.
    if (!isStop(m.wantGait) && (m.ourGait.empty() || isStop(m.ourGait)) && _stricmp(m.wantGait.c_str(), "MoveStart") != 0) {
        if (actor->NotifyAnimationGraphImpl(RE::BSFixedString("MoveStart"))) m.ourGait = "MoveStart";
    }
    if (actor->NotifyAnimationGraphImpl(RE::BSFixedString(m.wantGait.c_str()))) {
        m.ourGait = m.wantGait;
        ++m.gaitCaught;
        if (m.gaitLogs++ < 40)
            LOG_D(Sync, "npc {:08X} ({}): our copy took the host's '{}' after {} frames ({} caught up so far)", m.refForm,
                  m.name, m.wantGait, m.framesTried, m.gaitCaught);
    }
}

void logGait(RE::Actor* actor, Mirror& m, const ActorState& s, clock::time_point now) {
    const float speed = std::hypot(s.vel.x, s.vel.y);
    if (speed < 40.f || now - m.gaitLogAt < std::chrono::seconds(2) || m.gaitLogs >= 40) return;
    m.gaitLogAt = now;
    ++m.gaitLogs;
    LOG_D(Sync, "npc {:08X} ({}) gait: host speed {:.0f}, host's walk change '{}', ours took '{}'; ours: {}", m.refForm,
          m.name, speed, m.wantGait, m.ourGait, gaitValues(actor));
}

// First sight of one of the host's actors: which of our references is it?
void decide(Mirror& m, const View& v) {
    m.decided = true;
    if (v.refForm < 0xFF000000u && !g_swapped.count(v.refForm)) {
        m.localRef = v.refForm;
        return;
    }
    // Created while playing on the host (or of another kind than ours, see g_swapped), and
    // already shown here before (a body the host tells us about again, or one that came back
    // into range): the same copy of ours, not a new one.
    if (const auto known = g_ourIdOfHost.find(v.refForm); known != g_ourIdOfHost.end() && known->second != v.refForm) {
        auto* had = RE::TESForm::GetFormByID(known->second);
        auto* hadActor = had ? had->As<RE::Actor>() : nullptr;
        if (hadActor && !hadActor->IsDisabled()) {
            m.localRef = known->second;
            if (g_placed.count(m.localRef)) m.placed = m.localRef;
            return;
        }
    }
    // Ours under that id is switched off for the session: a copy is placed from the host's record.
    if (v.refForm < 0xFF000000u) return;
    // Created while playing on the host. A save both PCs loaded holds such actors under the
    // same id, so the same id with the same record behind it is the same actor.
    auto* form = RE::TESForm::GetFormByID(v.refForm);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    const auto ownBase = actor ? placeableBase(actor) : 0u;
    if (actor && v.baseForm && ownBase == v.baseForm && !anim_drive::standInBaseOf(actor) && !g_placed.count(v.refForm)) {
        m.localRef = v.refForm;
        if (g_hidden.erase(v.refForm)) {
            scriptEnable(actor, true);
            saveLeftOvers();
        }
        LOG_I(Sync, "npc {:08X} (net id {}): made while playing, and our game has the same actor under the same id "
                    "(record {:08X}): it came with the save",
              v.refForm, v.id, v.baseForm);
    } else {
        LOG_I(Sync, "npc {:08X} (net id {}): the host's game created it while playing; our game has {} under that id, so "
                    "a copy is placed from record {:08X}",
              v.refForm, v.id, actor ? std::format("another actor (record {:08X})", ownBase) : std::string("nothing"),
              v.baseForm);
    }
}

void requestCopy(Mirror& m, const View& v, clock::time_point now) {
    if (m.placePending || m.hostDead) return;
    if (!g_spawned || !v.baseForm) {
        if (!m.placeLogged)
            LOG_I(Sync, "npc {:08X} (net id {}): not shown here ({})", v.refForm, v.id,
                  v.baseForm ? "npc_spawned = 0" : "the host found no record to place it from");
        m.placeLogged = true;
        return;
    }
    if (m.placeTries >= 3 || now < m.placeAt) return;
    ++m.placeTries;
    m.placeAt = now + std::chrono::seconds(5);
    const NetId id = v.id;
    m.placePending = placeActor(v.baseForm, [id](std::uint32_t ref) { onPlaced(id, ref); });
    LOG_I(Sync, "npc {:08X} (net id {}): placing a copy from record {:08X} (try {}): {}", v.refForm, v.id, v.baseForm,
          m.placeTries, m.placePending ? "call sent" : "call REFUSED");
}

// The joining player visits the host's world: actors only our own game created (its own
// rolls of the same encounters) are hidden while the session lasts, and come back after.
void suppressLocalOnly(clock::time_point now) {
    if (!g_suppress || now - g_suppressAt < std::chrono::seconds(1)) return;
    // As the steward of our area, what our own game creates IS the world the others see.
    if (g_steward) return;
    g_suppressAt = now;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const auto here = player->GetPosition();
    // The host only sends what is around its own character, nearest first up to its limit.
    // So "the host doesn't send it" only means "the host's world doesn't have it" close to
    // the host and while the host is under its limit. (With more than two players any
    // other player's stand-in counts as the host here: a known shortcut.)
    std::vector<RE::NiPoint3> others;
    for (const auto& s : Puppets::get().standIns()) others.push_back(s.actor->GetPosition());
    if (others.empty() || g_mirrors.size() >= g_max.load()) return;
    // The host also sends what is around our own character (its stand-in of us), so an
    // actor near us that the host doesn't send isn't in the host's world either: one a
    // trigger box of the host's created in our game too (triggers.h) is hidden here.
    others.push_back(here);
    std::unordered_set<std::uint32_t> used;
    std::unordered_set<std::uint32_t> placingBases;  // records a copy of ours is being placed from right now
    for (const auto& [id, m] : g_mirrors) {
        if (m.localRef) used.insert(m.localRef);
        if (m.placePending && m.baseForm) placingBases.insert(m.baseForm);
    }
    for (const auto id : anim_drive::liveActors(1500)) {
        if (id < 0xFF000000u || used.count(id) || g_placed.count(id) || g_hidden.count(id) || g_paired.count(id)) continue;
        auto* actor = loadedActor(id);
        if (!actor || actor == player || anim_drive::standInBaseOf(actor) || isDead(actor)) continue;
        // Our own Mysterious Stranger comes and goes within seconds and has a job to do.
        if (combat_fx::keepLocal(actor)) continue;
        const auto p = actor->GetPosition();
        if (distance({here.x, here.y, here.z}, p) > g_range.load()) continue;
        bool nearHost = false;
        for (const auto& o : others) nearHost = nearHost || distance({o.x, o.y, o.z}, p) < g_range.load() * 0.8f;
        if (!nearHost) {
            g_localSeen.erase(id);
            continue;
        }
        auto& first = g_localSeen[id];
        if (first == clock::time_point{}) {
            first = now;
            // Help we called into our own game a moment ago (a vertibird to ride and its
            // crew, allies.h): ours to keep, though the host's game doesn't have it.
            if (allies::keepOwnSpawns() && g_keptOwn.size() < 64 && g_keptOwn.insert(id).second)
                LOG_I(Sync, "npcs: {:08X} ({}) exists only in our own game, created right after our own signal for help; "
                            "kept (the others don't see it)",
                      id, nameOf(actor));
        }
        if (g_keptOwn.count(id)) continue;
        // A moment (npc_suppress_after, 2 s) for the host to announce it, and for a copy of
        // ours to report in. Only a copy being placed from the same record holds it longer: the
        // first build waited while ANY copy was on its way, and a raider only the guest had
        // shot at the guest for 40 s before it went (Dec 21 test).
        if (placingBases.count(placeableBase(actor)) ||
            now - first < std::chrono::seconds(g_suppressAfter.load()))
            continue;
        const bool sent = scriptEnable(actor, false);
        g_hidden[id] = placeableBase(actor);
        saveLeftOvers();
        LOG_I(Sync, "npcs: {:08X} ({}) exists only in our own game (created while playing, the host doesn't have it); "
                    "hidden for the session: {}",
              id, nameOf(actor), sent ? "call sent" : "call REFUSED");
    }
}


// Guest: actors that are dead in the host's game and still alive in ours, by OUR reference id.
// Kept after the host stops sending them, so a copy that refused to die, or one whose area was
// not loaded at the time, is killed as soon as it is in our world again. In the Dec 21 test
// script kills "in our name" failed three times in a row on five raiders: they lay there alive,
// got back up once the host stopped sending them, and the guest fought a bandit the host had
// already killed. So the kill is tried in more ways, longer, and as the last resort our copy
// is hidden: a dead enemy walking around in one game is worse than a missing body.
struct DeathChase {
    std::uint32_t     hostRef = 0;
    std::string       name;
    bool              party = false;
    int               tries = 0;
    clock::time_point nextAt{}, heardAt{};
    bool              gaveUp = false;
};
std::unordered_map<std::uint32_t, DeathChase> g_deathChase;
std::uint64_t g_deathsFollowed = 0;
double        g_deathLagSum = 0., g_deathLagWorst = 0.;
constexpr int kKillTries = 6;

// The game's own kill (Actor::KillImpl, slot 0x117 of its table in CommonLibF4's numbering,
// which slot 0x110 in party_hits already proved on 1.11.240). The slot is checked to point
// into the game first. Health goes to nothing first, which is how a hit kills.
bool nativeKill(RE::Actor* actor, RE::Actor* killer) {
    if (!g_nativeKill) return false;
    constexpr std::size_t kKillImpl = 0x117;
    const auto* vtbl = *reinterpret_cast<const std::uintptr_t* const*>(actor);
    if (!vtbl || !rtti::inGameImage(reinterpret_cast<std::uintptr_t>(vtbl)) || !rtti::inGameImage(vtbl[kKillImpl]))
        return false;
    float hp = 100.f;
    party_hits::noteDying(actor->GetFormID());
    const party_hits::RealDamage real;
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
        hp = (std::max)(actor->GetActorValue(*avs->health), 1.f);
        actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(hp + 10.f));
    }
    actor->KillImpl(killer, hp + 10.f, true, false);
    return true;
}

std::string lifeInfo(RE::Actor* actor) {
    float hp = -1.f;
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) hp = actor->GetActorValue(*avs->health);
    std::uint32_t flags = 0;  // Actor::BOOL_FLAGS, read raw for the log
    std::memcpy(&flags, &actor->boolFlags, (std::min)(sizeof(flags), sizeof(actor->boolFlags)));
    const auto* npc = actor->GetNPC();
    return std::format("life state {}, health {:.0f}, essential {}, protected {}, record essential {}, in bleedout {}, "
                       "kill move {}",
                       static_cast<unsigned>(actor->lifeState), hp, (flags & (1u << 18)) != 0, (flags & (1u << 19)) != 0,
                       npc && npc->IsEssential(), (flags & (1u << 6)) != 0, (flags & (1u << 14)) != 0);
}

void noteHostDead(std::uint32_t ourRef, std::uint32_t hostRef, const std::string& name, bool party, clock::time_point now) {
    auto [it, isNew] = g_deathChase.try_emplace(ourRef);
    auto& c = it->second;
    c.party = c.party || party;
    if (!isNew) return;
    if (g_deathChase.size() > 4000) {  // a very long session: forget the oldest-looking half
        for (auto i = g_deathChase.begin(); i != g_deathChase.end() && g_deathChase.size() > 2000;)
            i = i->second.gaveUp ? g_deathChase.erase(i) : std::next(i);
    }
    c.hostRef = hostRef;
    c.name = name;
    // At once. (The first builds waited a quarter second for the host to say who killed it,
    // so the kill could be made in our name; kill XP is shared by the xp module either way.)
    c.nextAt = now;
    c.heardAt = now;
}

void chaseDeaths(clock::time_point now) {
    if (!g_deaths || g_deathChase.empty()) return;
    for (auto it = g_deathChase.begin(); it != g_deathChase.end();) {
        auto& c = it->second;
        const std::uint32_t ref = it->first;
        auto* form = RE::TESForm::GetFormByID(ref);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        if (!actor) {
            it = g_deathChase.erase(it);
            continue;
        }
        if (isDead(actor)) {
            const double lag = std::chrono::duration<double, std::milli>(now - c.heardAt).count();
            if (c.tries > 0) {
                ++g_deathsFollowed;
                g_deathLagSum += lag;
                g_deathLagWorst = (std::max)(g_deathLagWorst, lag);
            }
            static int logs = 0;
            if (c.tries > 1 || (c.tries == 1 && logs++ < 200))
                LOG_I(Sync, "npc {:08X} ({}): our copy is dead now, as on the host: {:.0f} ms after we heard of it, {} {}",
                      c.hostRef, c.name, lag, c.tries, c.tries == 1 ? "try" : "tries");
            it = g_deathChase.erase(it);
            continue;
        }
        if (c.gaveUp || actor->IsDisabled() || !actor->parentCell || !actor->Get3D() || now < c.nextAt) {
            ++it;
            continue;
        }
        ++c.tries;
        // Dec 21 night test (guest's log): the script kill "in our name" did nothing on 5 of 7
        // copies, and the copy stood for 1.5 s until the next try, a script kill naming nobody,
        // killed it within one frame. So the first try does everything that has worked, at
        // once: the copy's health goes below nothing (how a hit kills: the game lets it die
        // and fall by itself), and both script kills are sent. The game's own kill follows a
        // fifth of a second later if it still stands.
        c.nextAt = now + std::chrono::milliseconds(c.tries == 1 ? 200 : 800);
        RE::Actor* credit = nullptr;
        if (c.party) credit = xp::creditFor(true, ref);  // none when our player was already paid for it
        std::string how;
        bool sent = false;
        party_hits::noteDying(actor->GetFormID());
        const auto emptyHealth = [&] {
            auto* avs = RE::ActorValue::GetSingleton();
            if (!avs || !avs->health) return false;
            const float hp = actor->GetActorValue(*avs->health);
            const party_hits::RealDamage real;
            if (hp > -1.f) actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(hp + 5.f));
            return true;
        };
        if (c.tries == 1 || c.tries == 3 || c.tries == 5) {
            const bool emptied = emptyHealth();
            const bool named = credit && scriptKill(actor, credit);
            sent = scriptKill(actor, nullptr) || named || emptied;
            how = std::format("health {}, script kill{}", emptied ? "emptied" : "NOT emptied",
                              named ? " in our name (kill XP) and naming nobody" : " naming nobody");
        } else {
            sent = nativeKill(actor, credit);
            how = sent ? "the game's own kill" : "the game's own kill (not available; npc_native_kill = 0?)";
            if (!sent) sent = scriptKill(actor, nullptr);
        }
        static int tryLogs = 0;
        if (c.tries > 1 || tryLogs++ < 200)
            LOG_I(Sync, "npc {:08X} ({}): dead on the host{}, alive in our game; {} (try {} of {}): {}; ours: {}", c.hostRef,
                  c.name, c.party ? ", killed by the party" : "", how, c.tries, kKillTries, sent ? "done" : "REFUSED",
                  lifeInfo(actor));
        if (c.tries >= kKillTries) {
            c.gaveUp = true;
            const bool off = scriptEnable(actor, false);
            g_hidden[ref] = placeableBase(actor);
            saveLeftOvers();
            LOG_W(Sync, "npc {:08X} ({}): dead on the host, but our copy would not die after {} tries; HIDDEN for the session "
                        "so it can't fight on ({}); ours: {}",
                  c.hostRef, c.name, kKillTries, off ? "call sent" : "call REFUSED", lifeInfo(actor));
        }
        ++it;
    }
}
}  // namespace

// Guest: our copy is dead and the host's is alive. The host's game decides: a copy that stays
// dead here is a body on our screen while the same enemy still walks and shoots on the
// host's (Dec 21 test: "he was seeing stuff as dead but then it was still alive"). The host
// gets time to answer first: its own death of that actor may be a moment behind ours (a kill
// move plays longer there), and our own kill shot needs a round trip to kill it there. After
// that our copy is brought back to life by the game's script call (Actor.Resurrect) and
// follows the host again; when it then dies on the host, it dies here as any other.
namespace {
constexpr int kRaiseTries = 4;

void raiseIfHostLives(RE::Actor* actor, Mirror& m, std::uint32_t hostRef, float hostHealth, clock::time_point now) {
    if (!g_raise || !g_place || m.raiseGaveUp) return;
    // The host has it down to nothing: its death is on the way.
    if (hostHealth <= 0.011f && now - m.ownDeadAt < std::chrono::seconds(8)) return;
    // A kill move (Dogmeat's bite, a finisher) ends earlier here than on the host, where it
    // plays to its end before the actor counts as dead: more time for that one.
    std::uint32_t flags = 0;  // Actor::BOOL_FLAGS, as in lifeInfo
    std::memcpy(&flags, &actor->boolFlags, (std::min)(sizeof(flags), sizeof(actor->boolFlags)));
    const bool killMove = (flags & (1u << 14)) != 0;
    const auto wait = killMove ? std::chrono::milliseconds(8000)
                               : m.ownDeathReported ? std::chrono::milliseconds(4000) : std::chrono::milliseconds(2500);
    if (now - m.ownDeadAt < wait) return;
    if (m.raiseAt != clock::time_point{} && now - m.raiseAt < std::chrono::seconds(2)) return;
    if (m.raiseTries >= kRaiseTries) {
        m.raiseGaveUp = true;
        LOG_W(Sync, "npc {:08X} ({}): alive on the host ({:.0f}% health), but our copy stayed dead after {} tries to bring "
                    "it back; left as a body here; ours: {}",
              hostRef, m.name, hostHealth * 100.f, kRaiseTries, lifeInfo(actor));
        return;
    }
    m.raiseAt = now;
    ++m.raiseTries;
    const bool sent = scriptResurrect(actor);
    LOG_I(Sync, "npc {:08X} ({}): dead in our game for {:.1f} s, alive on the host ({:.0f}% health){}; brought back to life "
                "(try {} of {}): {}; ours: {}",
          hostRef, m.name, std::chrono::duration<double>(now - m.ownDeadAt).count(), hostHealth * 100.f,
          m.ownDeathReported ? ", our kill was not taken there" : "", m.raiseTries, kRaiseTries,
          sent ? "call sent" : "call REFUSED", lifeInfo(actor));
}

// The host has it out near us, and our own game keeps the same actor somewhere else: in
// another area, or in the holding place the game keeps random-encounter characters in until
// one of its own encounters brings them out (Gene the dog seller, test of Dec 22: with the
// host's game alone rolling encounters, ours never does). Ours is moved to where the host
// has it; once it is loaded there it follows the host's like every other copy.
constexpr int   kFetchTries = 3;
constexpr float kFetchMeters = 90.f;  // from our own character: well inside what our game has loaded

void fetch(Mirror& m, const View& v, clock::time_point now) {
    if (!g_fetch || !g_place || m.hostDead || m.localRef >= 0xFF000000u || m.fetchTries >= kFetchTries) return;
    if (m.fetchAt == clock::time_point{}) {
        m.fetchAt = now + std::chrono::seconds(1);  // a copy that is only still loading shows up by itself
        return;
    }
    if (now < m.fetchAt) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(m.localRef);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!player || !player->parentCell || !actor || actor->IsDeleted() || actor->IsDisabled() || isDead(actor) ||
        anim_drive::standInBaseOf(actor) || g_hidden.count(m.localRef))
        return;
    const auto& to = v.state.pos;
    const auto  us = player->GetPosition();
    if (distance(to, us) > kFetchMeters * kUnitsPerMeter) return;
    ++m.fetchTries;
    m.fetchAt = now + std::chrono::seconds(3);
    const auto was = actor->GetPosition();
    const auto* cell = actor->parentCell;
    const bool sent = scriptMoveNear(actor, player, to.x - us.x, to.y - us.y, to.z - us.z);
    LOG_I(Sync, "npc {:08X} ({}): the host has it at ({:.0f}, {:.0f}, {:.0f}), {:.0f} m from us, but our own game keeps "
                "it somewhere else (at ({:.0f}, {:.0f}, {:.0f}), cell {:08X}: an encounter the host's game started and "
                "ours didn't); moving ours there (try {} of {}): {}",
          v.refForm, nameOf(actor), to.x, to.y, to.z, distance(to, us) / kUnitsPerMeter, was.x, was.y, was.z,
          cell ? cell->GetFormID() : 0u, m.fetchTries, kFetchTries, sent ? "call sent" : "call REFUSED");
}
}  // namespace

void apply(const std::vector<View>& views) {
    if (!enabled()) {
        if (!g_mirrors.empty()) clear();
        return;
    }
    const auto now = clock::now();
    noteOwnAttack(now);
    for (auto& [id, m] : g_mirrors) m.seen = false;
    for (const auto& v : views) {
        auto& m = g_mirrors[v.id];
        const bool isNew = m.refForm == 0;
        m.refForm = v.refForm;
        m.baseForm = v.baseForm;
        m.seen = true;
        const auto& s = v.state;
        // Dead or alive by the host's newest word, not by the smoothed state, which shows
        // the host's game a moment in the past.
        const std::uint8_t lifeFlags = v.haveNewest ? static_cast<std::uint8_t>(s.flags | (v.newestFlags & (ActorFlags::kDead | ActorFlags::kPartyKill)))
                                                    : s.flags;
        m.hostDead = (lifeFlags & ActorFlags::kDead) != 0;
        m.partyKill = m.hostDead && (lifeFlags & ActorFlags::kPartyKill) != 0;
        // The host's game sent it a death animation: it is dead there (the flag is on its way).
        if (m.deathHeardAt != clock::time_point{}) {
            if (m.hostDead || now - m.deathHeardAt > std::chrono::seconds(2)) m.deathHeardAt = {};
            else m.hostDead = true;
        }
        if (m.hostDead) m.heldRagdoll.clear();

        if (!m.decided) decide(m, v);
        if (!m.localRef) {
            requestCopy(m, v, now);
            m.haveTarget = false;
            continue;
        }
        // Out in the host's world, still switched off in ours: an ambush or encounter the
        // host's game started (a guest's walk-in included, see triggers.h), which our game
        // never did. It is switched on here too, and follows the host's from then on.
        if (!m.hostDead && g_place) {
            auto* form = RE::TESForm::GetFormByID(m.localRef);
            auto* off = form ? form->As<RE::Actor>() : nullptr;
            if (off && off->IsDisabled() && !isDead(off) && !anim_drive::standInBaseOf(off) && !g_hidden.count(m.localRef) &&
                m.enableTries < 3 && now >= m.enableAt) {
                ++m.enableTries;
                m.enableAt = now + std::chrono::seconds(2);
                const bool sent = scriptEnable(off, true);
                LOG_I(Sync, "npc {:08X} ({}): out in the host's world but switched off in ours (an ambush or encounter "
                            "the host's game started); switching ours on (try {}): {}",
                      v.refForm, nameOf(off), m.enableTries, sent ? "call sent" : "call REFUSED");
            }
        }
        if (g_ourIdOfHost.size() < 20000 && g_ourIdOfHost.try_emplace(m.refForm, m.localRef).second)
            g_hostIdOfOurs[m.localRef] = m.refForm;
        // Dead on the host while ours isn't loaded (another area, a loading screen): it is
        // killed here once it is (chaseDeaths).
        if (m.hostDead && g_deaths) {
            auto* form = RE::TESForm::GetFormByID(m.localRef);
            auto* known = form ? form->As<RE::Actor>() : nullptr;
            if (known && !isDead(known))
                noteHostDead(m.localRef, v.refForm, m.name.empty() ? nameOf(known) : m.name, m.partyKill, now);
        }
        const char* why = nullptr;
        auto* actor = loadedActor(m.localRef, &why);
        if (!actor) {
            if (isNew || m.missingWhy != why)
                LOG_I(Sync, "npc {:08X} (net id {}): the host has it at ({:.0f}, {:.0f}, {:.0f}), but {}", v.refForm, v.id,
                      s.pos.x, s.pos.y, s.pos.z, why);
            m.missingWhy = why;
            m.haveTarget = false;
            letGo(m);
            fetch(m, v, now);
            continue;
        }
        m.fetchTries = 0;
        m.fetchAt = {};
        // Legendary on one PC, plain on the other: every game rolls that for itself when it fills
        // a leveled spot. The host's kind is the one everyone fights: ours is switched off for
        // the session and a copy from the host's record takes its place (legendary.h).
        if (!m.met && !m.placed && g_spawned && g_place && v.refForm < 0xFF000000u && m.localRef == v.refForm &&
            !m.hostDead && !isDead(actor) && !g_paired.count(m.localRef)) {
            const auto ownBase = placeableBase(actor);
            // The same for an enemy picked for another level (a Raider Scum here, a Raider
            // Veteran on the host): each game picks from the list by its own player's level
            // (zones.h, level_swap).
            const bool legendaryDiffers = g_legendarySwap && legendary::shouldSwap(ownBase, v.baseForm);
            const bool kindDiffers = !legendaryDiffers && zones::otherKind(ownBase, v.baseForm);
            if (legendaryDiffers || kindDiffers) {
                letGo(m);
                const bool sent = scriptEnable(actor, false);
                g_hidden[m.localRef] = ownBase;
                g_swapped.insert(m.localRef);
                saveLeftOvers();
                g_ourIdOfHost.erase(m.refForm);
                g_hostIdOfOurs.erase(m.localRef);
                if (kindDiffers) {
                    auto* theirs = RE::TESForm::GetFormByID(v.baseForm);
                    const auto* npc = theirs ? theirs->As<RE::TESNPC>() : nullptr;
                    const auto theirName = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
                    LOG_I(Sync, "npc {:08X} ({}): the host's game picked another kind of enemy for this spot ({}, record {:08X}; each "
                                "game picks by level); ours is switched off for the session ({}) and a copy of the host's kind is "
                                "placed",
                          v.refForm, nameOf(actor), theirName.empty() ? std::string_view("unnamed") : theirName, v.baseForm,
                          sent ? "call sent" : "call REFUSED");
                } else
                LOG_I(Sync, "npc {:08X} ({}): the host's is {} (record {:08X}), ours is {} (record {:08X}); ours is switched off for "
                            "the session ({}) and a copy of the host's kind is placed",
                      v.refForm, nameOf(actor), legendary::isLegendaryRecord(v.baseForm) ? "LEGENDARY" : "not legendary", v.baseForm,
                      legendary::isLegendaryRecord(ownBase) ? "LEGENDARY" : "not legendary", ownBase, sent ? "call sent" : "call REFUSED");
                m.localRef = 0;
                m.haveTarget = false;
                continue;
            }
        }
        const auto own = actor->GetPosition();
        const float gap = distance(s.pos, own) / kUnitsPerMeter;
        if (!m.met || m.missingWhy) {
            m.name = nameOf(actor);
            // A body the host tells us about again (npc_dead_resend), dead here too: nothing to say.
            static std::unordered_set<std::uint32_t> bodiesLogged;
            if (bodiesLogged.size() > 20000) bodiesLogged.clear();
            const bool quiet = m.hostDead && isDead(actor) && !bodiesLogged.insert(v.refForm).second;
            if (quiet) {
                m.met = true;
                m.missingWhy = nullptr;
            }
        }
        if (!m.met || m.missingWhy) {
            const auto* npc = actor->GetNPC();
            const std::uint32_t ownBase = npc ? npc->GetFormID() : 0;
            // Records made while playing (FF ids: a leveled actor's own copy) differ per PC by design.
            const bool baseDiffers = v.baseForm && ownBase && v.baseForm != ownBase && v.baseForm < 0xFF000000u &&
                                     ownBase < 0xFF000000u;
            LOG_I(Sync, "npc {:08X} ({}): taking it over from our own game; ours stood {:.1f} m from where the host "
                        "has it, ours {}, the host's {}{}",
                  v.refForm, m.name, gap, isDead(actor) ? "DEAD" : "alive", m.hostDead ? "DEAD" : "alive",
                  baseDiffers ? std::format("; DIFFERENT RECORD: the host's is {:08X}", v.baseForm) : std::string());
            if (!m.met) m.firstGap = gap;
            m.met = true;
            m.missingWhy = nullptr;
        }
        holdTalk(actor, m.localRef, m.name, (s.flags & ActorFlags::kCompanion) != 0);
        if (g_gearOn && g_place && !m.hostDead && !isDead(actor)) dressLike(m, v.id, actor, now);
        m.worstGap = (std::max)(m.worstGap, gap);
        m.target = s;
        m.targetAt = now;
        m.haveTarget = true;

        const bool ownDead = isDead(actor);
        // It died in our own game on a frame when it was still held to the host's animation,
        // and its fall was refused (anim_drive): played now.
        if (ownDead && !m.ownFallPlayed) {
            m.ownFallPlayed = true;
            if (const char* fall = m.driven == actor ? anim_drive::takeRefusedDeath(actor) : nullptr) {
                letGo(m);
                bool taken = false;
                {
                    anim_spy::Origin origin("our own game's death");
                    taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(fall));
                }
                LOG_I(Sync, "npc {:08X} ({}): died in our game while the host ran it; its own '{}' was held back a frame, "
                            "played now: {}",
                      v.refForm, m.name, fall, taken ? "taken" : "NOT taken");
            }
        } else if (!ownDead) {
            m.ownFallPlayed = false;
        }
        const float hostHealth = v.haveNewest ? v.newestHealth : s.health;
        if (!ownDead && !m.hostDead && g_health) syncHealth(actor, m, v.id, hostHealth, now);
        if (m.hostDead && !ownDead) {
            // Dead on the host: it dies here too (chaseDeaths, below, also after the host
            // stops sending it).
            if (!g_deaths) {
                if (!m.deadLogged)
                    LOG_W(Sync, "npc {:08X} ({}): dead on the host, alive in our game (npc_deaths = 0)", v.refForm, m.name);
                m.deadLogged = true;
            } else {
                noteHostDead(m.localRef, v.refForm, m.name, m.partyKill, now);
            }
        } else if (ownDead && !m.hostDead) {
            if (!m.ownDeadLogged) {
                // It died in our game first. If that was our doing, the host has to hear the
                // rest of the damage; otherwise the host's game is right and ours is out of step.
                m.ownDeadLogged = true;
                m.ownDeadAt = now;
                m.raiseAt = {};
                m.raiseTries = 0;
                m.raiseGaveUp = false;
                if (g_damage && ownAttackRecent(now) && !m.ownDeathReported) {
                    m.ownDeathReported = true;
                    queueHit(v.id, (m.haveHealth ? m.lastSetHealth : 1.f) + 0.05f);
                    LOG_I(Sync, "npc {:08X} ({}): we killed it in our game; the rest of its health sent to the host as our "
                                "hit",
                          v.refForm, m.name);
                } else {
                    LOG_W(Sync, "npc {:08X} ({}): DEAD in our game, alive on the host, and not by our own attack", v.refForm,
                          m.name);
                }
            }
            raiseIfHostLives(actor, m, v.refForm, hostHealth, now);
        } else if (!ownDead && m.ownDeadLogged) {
            // On its feet again here (brought back, below): a later death is a new one.
            if (m.raiseTries > 0)
                LOG_I(Sync, "npc {:08X} ({}): our copy lives again, as on the host (after {} tries); the host runs it again",
                      v.refForm, m.name, m.raiseTries);
            m.ownDeadLogged = false;
            m.ownDeathReported = false;
            m.haveHealth = false;
            m.ownPending = 0.f;
            m.raiseTries = 0;
        }
        // A body is not run from here: how the host's falls and where it lies comes with the
        // host's body reports (objects).
        if (!g_place || m.hostDead || ownDead) {
            letGo(m);
            m.seatRef = 0;
            continue;
        }
        // In furniture, as the host's is: the game places and animates it.
        const bool seated = seat(actor, m, s, now);
        // A ragdoll the host's game sent it and no death followed: a knock-down. Played now,
        // unless ours is in furniture: an event on top of what the game plays there could break
        // it. The host's falls out of its furniture; ours is played once it is out too.
        if (!m.heldRagdoll.empty() && now - m.heldRagdollAt > std::chrono::milliseconds(150)) {
            if (!seated) {
                const std::string name = std::exchange(m.heldRagdoll, {});
                anim_spy::Origin origin("the host's npc event");
                const bool taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(name.c_str()));
                if (taken) ++m.eventsTaken;
                LOG_D(Sync, "npc {:08X} ({}): the host's '{}' was no death (it lives there 150 ms later); played now: {}",
                      v.refForm, m.name, name, taken ? "taken" : "NOT taken");
            } else if (now - m.heldRagdollAt > std::chrono::seconds(2)) {
                LOG_D(Sync, "npc {:08X} ({}): the host's '{}' not played: ours is still in furniture 2 s later",
                      v.refForm, m.name, m.heldRagdoll);
                m.heldRagdoll.clear();
            }
        }
        if (seated) continue;

        if (g_anim) {
            anim_drive::drive(actor, s);
            m.driven = actor;
            // A creature on its way out of hiding after one of the host's trigger boxes ran
            // here (triggers.h) plays its own way out: our game's events are let through.
            const bool waking = triggers::waking(actor->GetPosition());
            if (waking != m.waking) {
                m.waking = waking;
                LOG_D(Sync, "npc {:08X} ({}): {}", v.refForm, m.name,
                      waking ? "one of the host's trigger boxes just ran here; our game's own animation is let through "
                               "while it wakes"
                             : "awake; only the host's animation from now on");
            }
            anim_drive::setMirror(actor, g_hold.load() && !waking);
            if (g_restrain && !m.restrained) {
                m.restrained = true;
                const bool sent = scriptRestrain(actor, true);
                LOG_D(Sync, "npc {:08X} ({}): restrained by script (npc_restrain): {}", v.refForm, m.name,
                      sent ? "call sent" : "call REFUSED");
            }
            logGait(actor, m, s, now);
            const bool wantDrawn = (s.flags & ActorFlags::kWeaponDrawn) != 0;
            anim_drive::setWeaponWant(actor, wantDrawn);
            if (actor->GetWeaponMagicDrawn() == wantDrawn) {
                m.weaponTicks = 0;
                m.weaponTries = 0;
            } else if (++m.weaponTicks >= (m.weaponTries < 3 ? 10 : 60)) {
                // Kept at until ours matches: a copy placed a moment ago refuses the first
                // tries, and gave up after three before, so it stood in the fight with no gun
                // while the host's fired (8 of 10 raider copies in the Dec 21 test).
                m.weaponTicks = 0;
                ++m.weaponTries;
                anim_spy::Origin origin("the host's npc weapon");
                actor->DrawWeaponMagicHands(wantDrawn);
                if (m.weaponTries <= 3 || m.weaponTries % 10 == 0)
                    LOG_D(Sync, "npc {:08X} ({}): the host's has its weapon {}, ours not: {} (try {})", v.refForm, m.name,
                          wantDrawn ? "out" : "away", wantDrawn ? "drawing" : "putting away", m.weaponTries);
            }
        }

        if (now - m.stateAt > std::chrono::seconds(g_stateEvery.load())) {
            m.stateAt = now;
            const float speed = std::hypot(s.vel.x, s.vel.y);
            LOG_D(Sync, "npc {:08X} ({}) state: host at ({:.0f}, {:.0f}, {:.0f}) heading {:.2f} speed {:.0f} flags {:02X} "
                        "hp {:.2f}; our copy was up to {:.1f} m off before placement; events from the host {} ({} taken); "
                        "ours: {}; animation: {}",
                  v.refForm, m.name, s.pos.x, s.pos.y, s.pos.z, s.yaw, speed, s.flags, s.health, m.worstGap, m.events,
                  m.eventsTaken, anim_spy::actorState(actor), m.driven ? anim_drive::describe(actor) : "not driven");
            m.worstGap = 0.f;
        }
    }
    for (auto it = g_mirrors.begin(); it != g_mirrors.end();) {
        if (it->second.seen) {
            ++it;
            continue;
        }
        auto& m = it->second;
        letGo(m);
        // A body lies where the host's lies: bodies fall their own way on every PC. Dec 21
        // test: SetPosition here never moved one (the same raiders lay 4.0, 1.2 and 5.4 m
        // off a minute later), and a dead actor's reference doesn't follow its ragdoll, so
        // these positions were no measure either. The host now tells where each body's
        // centre bone lies (objects, every few seconds) and ours is moved through its
        // physics; here it is only logged.
        if (g_bodies && m.hostDead && m.haveTarget && m.localRef) {
            auto* form = RE::TESForm::GetFormByID(m.localRef);
            auto* body = form ? form->As<RE::Actor>() : nullptr;
            if (body && isDead(body) && body->Get3D())
                LOG_I(Sync, "npc {:08X} ({}): dead; the host stopped sending it; where its body lies comes with the host's "
                            "body reports{}",
                      m.refForm, m.name, objects::bodyInUse(m.localRef) ? " (it is being carried, or was just now)" : "");
        }
        if (m.placed) removeCopy(m.placed, "the host stopped sending its actor");
        if (m.met && !m.hostDead)
            LOG_I(Sync, "npc {:08X} ({}): the host stopped sending it; back to our own game ({} events replayed)",
                  m.refForm, m.name, m.events);
        it = g_mirrors.erase(it);
    }
    g_mirroredRefs.clear();
    for (const auto& [id, m] : g_mirrors)
        if (m.localRef) g_mirroredRefs.insert(m.localRef);

    chaseDeaths(now);
    suppressLocalOnly(now);

    if (now - g_guestSummaryAt > std::chrono::seconds(10)) {
        g_guestSummaryAt = now;
        int shown = 0, missing = 0, dead = 0;
        for (const auto& [id, m] : g_mirrors) {
            if (!m.haveTarget) ++missing;
            else if (m.hostDead) ++dead;
            else ++shown;
        }
        std::vector<std::string> lines;
        if (!g_mirrors.empty()) {
            lines.push_back(std::format("npcs (guest): the host sends {} actors; {} follow the host here, {} are not "
                                        "loaded in our game, {} are dead on the host; {} copies placed by us, {} of "
                                        "our own game's actors hidden; {} companions of the host closed to talk",
                                        g_mirrors.size(), shown, missing, dead, g_placed.size(), g_hidden.size(),
                                        g_talkBlocked.size()));
            LOG_D(Sync, "{}", lines.back());
            int seated = 0;
            for (const auto& [id, m] : g_mirrors)
                if (m.seatRef) ++seated;
            lines.push_back(std::format("npcs (guest) furniture: {} of our copies in furniture now; put in {} times, "
                                        "taken out {}, would not stay {}{}",
                                        seated, g_seatsIn, g_seatsOut, g_seatsFailed,
                                        g_furniture.load() ? "" : " (npc_furniture 0)"));
            if (seated || g_seatsIn || g_seatsFailed) LOG_D(Sync, "{}", lines.back());
        }
        if (g_deathsFollowed > 0) {
            lines.push_back(std::format("npcs (guest): {} of the host's deaths followed here, on average {:.0f} ms after we "
                                        "heard of them, at worst {:.0f} ms",
                                        g_deathsFollowed, g_deathLagSum / static_cast<double>(g_deathsFollowed),
                                        g_deathLagWorst));
            LOG_D(Sync, "{}", lines.back());
        }
        publishDebug(std::move(lines));
    }
}

void afterLoad() { g_checkOldIn = 180; }

void frame() {
    if (g_checkOldIn > 0 && --g_checkOldIn == 0) checkLeftOvers();
    if (g_mirrors.empty() || !g_place) return;
    const auto now = clock::now();
    for (auto& [id, m] : g_mirrors) {
        if (!m.haveTarget || m.hostDead) continue;
        if (m.seatRef || now < m.seatWaitUntil) continue;  // in furniture: the game places it
        auto* actor = m.localRef ? loadedActor(m.localRef) : nullptr;
        if (!actor || isDead(actor)) continue;
        const float dt = (std::min)(std::chrono::duration<float>(now - m.targetAt).count(), 0.15f);
        const auto& s = m.target;
        actor->SetPosition(RE::NiPoint3(s.pos.x + s.vel.x * dt, s.pos.y + s.vel.y * dt, s.pos.z + s.vel.z * dt), true);
        actor->SetHeading(s.yaw);
        if (g_gaitFix && g_events && m.driven == actor) chaseGait(actor, m, now);
    }
}

void playEvent(NetId id, const std::string& name) {
    const auto it = g_mirrors.find(id);
    if (it == g_mirrors.end() || name.empty()) return;
    auto& m = it->second;
    ++m.events;
    if (!g_events || !g_place || !m.haveTarget || m.hostDead) return;
    auto* actor = m.localRef ? loadedActor(m.localRef) : nullptr;
    if (!actor || isDead(actor)) return;
    // How the host's actor falls dead is not replayed on a copy that still lives: in the Dec 21
    // night test the copy played the host's 'DeathAnimHitLocation' alive, was killed 1.5 s
    // later, played its own death animation on top, and its body would not move to where the
    // host's lay afterwards (1.2 m off after every try). Our copy dies here instead, now, and
    // falls the game's own way; where it comes to lie follows the host's body.
    if (g_deaths && anim_drive::isDeathEvent(name.c_str())) {
        const auto now = clock::now();
        if (_strnicmp(name.c_str(), "DeathAnim", 9) == 0) {
            m.deathHeardAt = now;
            m.hostDead = true;
            m.heldRagdoll.clear();
            noteHostDead(m.localRef, m.refForm, m.name.empty() ? nameOf(actor) : m.name, m.partyKill, now);
            letGo(m);
            LOG_D(Sync, "npc {:08X} ({}): the host's '{}' means it died there; ours dies now", m.refForm, m.name, name);
            chaseDeaths(now);
        } else {
            // A ragdoll is a death or a knock-down: the host's next word tells which.
            m.heldRagdoll = name;
            m.heldRagdollAt = now;
        }
        return;
    }
    // In furniture here: the game animates it, and an event on top could break that. (A death
    // is handled above all the same: a copy in a chair dies with the host's.)
    if (m.seatRef || clock::now() < m.seatWaitUntil) return;
    // Sitting down, lying down, getting up, paired animations: the host's game prepared its
    // actor for these (put it into the furniture, loaded the furniture's animations). Ours
    // is not prepared, or is only just going in on its own. Dec 21 test: the host's
    // 'sitStartFromStand' replayed on a raider half a second after our own game had sat it
    // down crashed the game inside the animation system.
    if (animEventNeedsGameSetup(name)) {
        ++m.eventsHeld;
        if (m.eventLogs < 40) {
            ++m.eventLogs;
            LOG_D(Sync, "npc {:08X} ({}): the host's '{}' not replayed: it only works on an actor the game has "
                        "put into furniture or paired up itself ({} such so far)",
                  m.refForm, m.name, name, m.eventsHeld);
        }
        return;
    }
    bool taken = false;
    {
        anim_spy::Origin origin("the host's npc event");
        taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(name.c_str()));
    }
    if (isMoveEvent(name)) {
        m.wantGait = name;
        m.wantSince = clock::now();
        m.framesTried = 0;
        if (taken || !g_gaitFix) m.ourGait = name;  // else frame() keeps sending it
    } else if (taken && _stricmp(name.c_str(), "returnToDefault") == 0) {
        m.ourGait.clear();  // standing again, as the host's is
        m.wantGait.clear();
    }
    if (taken) ++m.eventsTaken;
    if (m.eventLogs < 40) {
        ++m.eventLogs;
        LOG_D(Sync, "npc {:08X} ({}): the host's '{}' replayed: {}", m.refForm, m.name, name, taken ? "taken" : "NOT taken");
    } else {
        LOG_T(Sync, "npc {:08X}: the host's '{}' replayed: {}", m.refForm, name, taken ? "taken" : "NOT taken");
    }
}

std::vector<Hit> takeHits() {
    std::scoped_lock lock(g_hitMtx);
    return std::exchange(g_hits, {});
}

void applyHit(std::uint32_t refForm, float fraction, NetId attacker) {
    const auto by = std::format("the player with avatar {}", attacker);
    static int logs = 0;
    auto* actor = loadedActor(refForm);
    auto* avs = RE::ActorValue::GetSingleton();
    if (!actor || !avs || !avs->health || !(fraction > 0.f)) return;
    if (isDead(actor)) return;  // already dead here: nothing to add
    const float maxHp = actor->GetPermanentActorValue(*avs->health);
    if (maxHp <= 0.f) return;
    const float points = (std::min)(fraction, 1.2f) * maxHp;
    const float before = actor->GetActorValue(*avs->health);
    // Inside that player's grenade going off here, our own game has already taken off what
    // the blast does (party_hits: on the host it counts), so the thrower's word for the same
    // blast is left out, unless it says the actor died: then it dies here too.
    if (party_hits::inCountingBlast(actor) && points < before) {
        if (logs++ < 200)
            LOG_D(Sync, "npcs: {:08X} ({}) hit by {} for {:.0f} inside that player's grenade blast: left out, our own game "
                        "counted the blast (health {:.0f})",
                  refForm, nameOf(actor), by, points, before);
        return;
    }
    // The same for the fire or gas that player's weapon left behind: our copy of it burns
    // the actor in our game already (hazards.h).
    if (hazards::inOthersHazard(actor) && points < before) {
        if (logs++ < 200)
            LOG_D(Sync, "npcs: {:08X} ({}) hit by {} for {:.0f} while it stands in a fire or cloud another player's game "
                        "told us of: left out, our own copy burns it (health {:.0f})",
                  refForm, nameOf(actor), by, points, before);
        return;
    }
    // Real also when it lands beside that player's grenade going off here.
    const party_hits::RealDamage real;
    actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -points);
    const float after = actor->GetActorValue(*avs->health);
    aggro::noteHit(refForm, attacker, (std::min)(fraction, 1.2f));  // threat for the one who did it
    legendary::guestHit(refForm);  // a legendary under half health mutates, also by a guest's hit
    // A guest's shot that left it with a sliver (under 1% or half a point) killed it in the
    // guest's game: it dies here too, now, not on the guest's next hit (Dec 21 test: "30 -> 0"
    // stood for a second until the guest's "rest of its health" hit came).
    // Not an actor that can only go down (essential: Dogmeat, a companion) or is down already:
    // the game takes it down by itself, and a kill call there does nothing (Dec 21 test: "it
    // dies" for Dogmeat at -30 health).
    const auto life = static_cast<unsigned>(actor->lifeState);
    const auto* npcRecord = actor->GetNPC();
    // (Essential by its record, or made so by a quest for this one actor: allies.h.)
    const bool onlyDowned = life == 7u || life == 8u || (npcRecord && npcRecord->IsEssential()) || allies::cantDie(actor);
    const bool kill = after <= (std::max)(0.5f, maxHp * 0.01f) && !isDead(actor) && !onlyDowned;
    if (kill && after > 0.f) actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(after + 1.f));
    if (kill) party_hits::noteDying(actor->GetFormID());
    if (kill) xp::notePartyKill(refForm, "a guest's hit");
    const bool sent = kill ? scriptKill(actor, xp::creditFor(true, refForm)) : false;
    if (logs < 200 || kill) {
        ++logs;
        LOG_D(Sync, "npcs: {:08X} ({}) hit by {} for {:.0f} ({:.1f}% of {:.0f}): health {:.0f} -> {:.0f}{}", refForm,
              nameOf(actor), by, points, fraction * 100.f, maxHp, before, after,
              kill ? (sent ? "; it dies (call sent)" : "; it should die but the call was REFUSED") : "");
    }
}

void hurtPlayer(float points) {
    static int logs = 0;
    static float total = 0.f;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avs = RE::ActorValue::GetSingleton();
    if (!player || !player->parentCell || !avs || !avs->health || !(points > 0.f)) return;
    if (!g_playerDamage) {
        if (logs++ < 5) LOG_D(Sync, "damage: the host sent {:.0f} damage for us; not applied (player_damage = 0)", points);
        return;
    }
    const float before = player->GetActorValue(*avs->health);
    const party_hits::RealDamage real;
    player->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(std::min)(points, 5000.f));
    const float after = player->GetActorValue(*avs->health);
    total += points;
    if (logs++ < 60)
        LOG_D(Sync, "damage: we took {:.0f} worked out on the host: health {:.0f} -> {:.0f} ({:.0f} taken this way so far)",
              points, before, after, total);
}

void clear() {
    g_wantGear.clear();
    {
        std::scoped_lock lock(g_hitMtx);
        g_hits.clear();
    }
    if (!g_mirrors.empty())
        LOG_I(Sync, "npcs: giving {} of the host's actors back to our own game", g_mirrors.size());
    for (auto& [id, m] : g_mirrors) {
        letGo(m);
        if (m.placed) removeCopy(m.placed, "session over");
    }
    g_mirrors.clear();
    g_mirroredRefs.clear();
    g_steward = false;
    g_deathChase.clear();
    g_deathsFollowed = 0;
    g_deathLagSum = g_deathLagWorst = 0.;
    g_ourIdOfHost.clear();
    g_hostIdOfOurs.clear();
    g_paired.clear();
    for (const auto& [id, base] : g_hidden) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (auto* actor = form ? form->As<RE::Actor>() : nullptr) {
            scriptEnable(actor, true);
            LOG_I(Sync, "npcs: {:08X} is shown again (session over)", id);
        }
    }
    for (const auto& [id, base] : g_talkBlocked) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (auto* actor = form ? form->As<RE::Actor>() : nullptr) {
            scriptBlockActivation(actor, false, false);
            LOG_I(Sync, "npcs: {:08X} can be talked to again (session over)", id);
        }
    }
    const bool changed = !g_hidden.empty() || !g_placed.empty() || !g_talkBlocked.empty();
    g_talkBlocked.clear();
    g_hidden.clear();
    g_swapped.clear();
    g_placed.clear();  // what is left are bodies, which stay
    g_localSeen.clear();
    g_keptOwn.clear();
    if (changed) saveLeftOvers();
    publishDebug({});
}

void takeOver() {
    g_wantGear.clear();
    {
        std::scoped_lock lock(g_hitMtx);
        g_hits.clear();
    }
    int placed = 0;
    for (auto& [id, m] : g_mirrors) {
        letGo(m);
        if (m.placed) ++placed;
    }
    LOG_I(Sync, "npcs: the session is ours to host: {} actors that showed the old host's are run by our own game from "
                "now on; {} of them are copies we placed, which stay",
          g_mirrors.size(), placed);
    g_mirrors.clear();
    g_deathChase.clear();
    g_ourIdOfHost.clear();
    g_hostIdOfOurs.clear();
    g_paired.clear();
    // The old host's companions were not ours to talk to; nobody holds them now.
    for (const auto& [id, base] : g_talkBlocked) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (auto* actor = form ? form->As<RE::Actor>() : nullptr) scriptBlockActivation(actor, false, false);
    }
    const bool changed = !g_talkBlocked.empty();
    g_talkBlocked.clear();
    g_localSeen.clear();
    // What we hid because the old host's world did not have it stays hidden, and the copies
    // stay listed: a save made now is tidied the same way after a load (afterLoad).
    if (changed) saveLeftOvers();
    publishDebug({});
}

void setSteward(bool steward) {
    if (g_steward.exchange(steward) == steward) return;
    main_thread::post([steward] {
        LOG_I(Sync, "npcs: our game {} the NPCs of this area for the players around us{}",
              steward ? "now runs" : "no longer runs",
              steward ? " (the host's game has nothing loaded here; ours is the lower player number)" : "");
        if (!steward) stopHost();
    });
}

bool mirrored(std::uint32_t ourRef) { return g_mirroredRefs.count(ourRef) != 0; }

bool fateKill(std::uint32_t ref, int attempt) {
    auto* actor = loadedActor(ref);
    if (!actor || isDead(actor)) return false;
    party_hits::noteDying(ref);
    if (attempt % 2 == 0) return nativeKill(actor, nullptr) || scriptKill(actor, nullptr);
    bool emptied = false;
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
        const float hp = actor->GetActorValue(*avs->health);
        const party_hits::RealDamage real;
        if (hp > -1.f) actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(hp + 5.f));
        emptied = true;
    }
    return scriptKill(actor, nullptr) || emptied;
}

void forgetDeath(std::uint32_t ourRef) { g_deathChase.erase(ourRef); }

void applyGear(NetId id, const std::vector<EquippedItem>& items) {
    auto sorted = items;
    for (auto& it : sorted) std::sort(it.mods.begin(), it.mods.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const EquippedItem& a, const EquippedItem& b) { return a.form != b.form ? a.form < b.form : a.mods < b.mods; });
    auto& w = g_wantGear[id];
    if (w.revision != 0 && w.items == sorted) return;
    w.items = std::move(sorted);
    ++w.revision;
}

bool pair(std::uint32_t hostRef, std::uint32_t ourRef) {
    if (!hostRef || !ourRef) return false;
    if (const auto it = g_ourIdOfHost.find(hostRef); it != g_ourIdOfHost.end() && it->second == ourRef) {
        g_paired.insert(ourRef);
        return false;
    }
    if (g_ourIdOfHost.size() >= 20000) return false;
    auto* form = RE::TESForm::GetFormByID(ourRef);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (const auto old = g_ourIdOfHost.find(hostRef); old != g_ourIdOfHost.end()) g_hostIdOfOurs.erase(old->second);
    g_ourIdOfHost[hostRef] = ourRef;
    g_hostIdOfOurs[ourRef] = hostRef;
    g_paired.insert(ourRef);
    if (!actor) return true;  // a thing, not an actor: only the ids are matched
    // Hidden as "only our game has it" before the host told who is who: shown again.
    if (g_hidden.erase(ourRef)) {
        scriptEnable(actor, true);
        saveLeftOvers();
    }
    g_localSeen.erase(ourRef);
    // The host's actor is shown by a copy we placed, or by nothing yet: by ours from now on.
    for (auto& [id, m] : g_mirrors) {
        if (m.refForm != hostRef || m.localRef == ourRef) continue;
        const auto copy = m.placed;
        letGo(m);
        m.placed = 0;
        m.placePending = false;
        m.localRef = ourRef;
        m.decided = true;
        m.met = false;
        m.haveTarget = false;
        if (copy && copy != ourRef) removeCopy(copy, "our own game's actor of the same encounter role shows the host's now");
    }
    LOG_I(Sync, "npc {:08X}: the host's actor and our own {:08X} ({}) fill the same role of a random encounter; ours "
                "shows the host's from now on (it keeps its own lines and trade)",
          hostRef, ourRef, nameOf(actor));
    return true;
}

bool companionBlocked(std::uint32_t ref) { return g_talkBlocked.count(ref) != 0; }
int lifeHere(std::uint32_t ref, bool mustBeLoaded) {
    auto* form = RE::TESForm::GetFormByID(ref);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!actor || actor->IsDeleted() || actor == RE::PlayerCharacter::GetSingleton() || anim_drive::standInBaseOf(actor))
        return -1;
    if (isDead(actor)) return 0;
    if (actor->IsDisabled()) return -1;
    if (mustBeLoaded && (!actor->parentCell || !actor->Get3D())) return -1;
    return 1;
}

bool hostSaysLife(std::uint32_t ref, bool alive) {
    if (!enabled()) return false;
    const char* why = nullptr;
    auto* actor = loadedActor(ref, &why);
    if (!actor || actor == RE::PlayerCharacter::GetSingleton() || anim_drive::standInBaseOf(actor)) return false;
    const auto now = clock::now();
    if (!alive) {
        if (!g_deaths || isDead(actor)) return false;
        // A chase that gave up earlier gets a fresh start: the check has seen it standing since.
        if (const auto it = g_deathChase.find(ref); it != g_deathChase.end() && it->second.gaveUp) g_deathChase.erase(it);
        noteHostDead(ref, ref, nameOf(actor), false, now);
        chaseDeaths(now);
        return true;
    }
    if (!g_raise || !g_place || !isDead(actor) || objects::bodyInUse(ref)) return false;
    const bool sent = scriptResurrect(actor);
    LOG_I(Sync, "npc {:08X} ({}): dead in our game and alive in the host's for a while (drift check); brought back to "
                "life: {}; ours: {}",
          ref, nameOf(actor), sent ? "call sent" : "call REFUSED", lifeInfo(actor));
    return sent;
}

std::uint32_t hostIdOf(std::uint32_t ours, bool weHost) {
    if (weHost) return ours;
    if (const auto it = g_hostIdOfOurs.find(ours); it != g_hostIdOfOurs.end()) return it->second;
    return ours < 0xFF000000u ? ours : 0;
}

std::uint32_t ourIdOf(std::uint32_t hosts, bool weHost) {
    if (weHost) return hosts;
    if (const auto it = g_ourIdOfHost.find(hosts); it != g_ourIdOfHost.end()) return it->second;
    return hosts < 0xFF000000u ? hosts : 0;
}

std::vector<std::uint32_t> hostCompanions() {
    std::vector<std::uint32_t> out;
    for (const auto& [id, sent] : g_sent)
        if (sent.companion) out.push_back(id);
    return out;
}

std::vector<std::string> debugLines() {
    std::vector<std::string> lines;
    {
        std::scoped_lock lock(g_debugMtx);
        lines = g_debug;
    }
    for (auto& line : aggro::debugLines()) lines.push_back(std::move(line));
    for (auto& line : encounters::debugLines()) lines.push_back(std::move(line));
    for (auto& line : settlements::debugLines()) lines.push_back(std::move(line));
    for (auto& line : xp::debugLines()) lines.push_back(std::move(line));
    for (auto& line : quests::debugLines()) lines.push_back(std::move(line));
    for (auto& line : drift_check::debugLines()) lines.push_back(std::move(line));
    for (auto& line : rewards::debugLines()) lines.push_back(std::move(line));
    for (auto& line : objects::debugLines()) lines.push_back(std::move(line));
    for (auto& line : throwables::debugLines()) lines.push_back(std::move(line));
    for (auto& line : triggers::debugLines()) lines.push_back(std::move(line));
    for (auto& line : fx::debugLines()) lines.push_back(std::move(line));
    for (auto& line : suit::debugLines()) lines.push_back(std::move(line));
    for (auto& line : papers::debugLines()) lines.push_back(std::move(line));
    for (auto& line : gore::debugLines()) lines.push_back(std::move(line));
    for (auto& line : legendary::debugLines()) lines.push_back(std::move(line));
    for (auto& line : allies::debugLines()) lines.push_back(std::move(line));
    for (auto& line : zones::debugLines()) lines.push_back(std::move(line));
    for (auto& line : fates::debugLines()) lines.push_back(std::move(line));
    for (auto& line : status::debugLines()) lines.push_back(std::move(line));
    for (auto& line : combat_fx::debugLines()) lines.push_back(std::move(line));
    return lines;
}

}  // namespace wp::plugin::npcs
