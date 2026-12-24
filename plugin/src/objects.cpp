#include "objects.h"
#include "session_role.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <iterator>
#include <mutex>
#include <numbers>
#include <unordered_map>
#include <unordered_set>

#include "anim_drive.h"
#include "crash_log.h"
#include "npcs.h"
#include "main_thread.h"
#include "rtti_peek.h"
#include "puppets.h"
#include "throwables.h"
#include "workshop.h"

namespace wp::plugin::objects {
namespace {

using clock = std::chrono::steady_clock;
constexpr float kUnitsPerMeter = 70.f;
constexpr float kDegrees = 180.f / std::numbers::pi_v<float>;

std::atomic<bool>  g_on{true};
std::atomic<int>   g_every{3};
std::atomic<float> g_range{40.f * kUnitsPerMeter};
std::atomic<int>   g_max{600};
std::atomic<bool>  g_place{true};
std::atomic<bool>  g_hold{true};
constexpr int      kMotionDynamic = 1, kMotionKeyframed = 2;
int                g_holds = 0, g_releases = 0, g_lostCount = 0, g_holdLogs = 0;
std::atomic<bool>  g_copies{true};
std::atomic<bool>  g_hostWorld{true};   // object_host_world: the host's world is the one everyone sees
std::atomic<bool>  g_pickups{true};     // object_pickups: an item taken from the world is gone for everyone

struct Tracked {
    RE::NiPointer<RE::TESObjectREFR> ref;
    std::uint32_t     base = 0;
    RE::NiPoint3      pos;
    RE::NiPoint3      angle;
    Vec3              vel;
    clock::time_point firstSeen{}, readAt{}, movedAt{};
    bool              moving = false;      // our game is moving it and we are reporting that
    bool              reported = false;    // we told the others about it at least once
    // Another player's reports are moving it here.
    clock::time_point drivenAt{};
    PlayerId          drivenBy = kNoPlayer;
    clock::time_point calledAt{};
    // A copy we placed of an item another player dropped: whose, and its id there.
    PlayerId          copyOf = kNoPlayer;
    std::uint32_t     copyRef = 0;
    // An item made while playing that we saw appear right next to our own character during
    // the session: one we dropped. Any other such item was lying there before.
    bool              ourDrop = false;
    bool              retell = false;      // a player joined since we told the others about it
    bool              baseline = false;    // host: the others were told where it lies in the host's world
    bool              hostHas = false;     // guest: the host's game has this very item too (the same save)
    // Guest: the host has said where this object of the world lies. Until then what our own
    // game does to it stays here: second Steam test, the guest's kickball lay 8 m from the
    // host's, and the guest's game "moved" the host's over to its own place.
    bool              hostSaid = false;
    bool              inHand = false;   // we carried it ourselves: ours to report, whatever the host said
    // An item of the world (not made while playing) that we took into our inventory and have
    // dropped again: the game gives it back its old id, so it is not an FF item and would not
    // be told as a drop (Dec 20 test: the guest took the kickball, dropped it, and the host,
    // whose game had switched that ball off, never saw it again).
    bool              worldDrop = false;
    // Being put somewhere makes an object settle for a moment (it drops a little, rolls):
    // that is not us moving it, and is not reported until this time.
    clock::time_point quietUntil{};
    // Taken out of our own physics (keyframed) while another player's reports move it:
    // otherwise gravity pulls it down between two reports and the next one yanks it back
    // (third Steam test: a carried object "falls to the ground, teleports back up").
    bool              held = false;
    // Where it lay before our game began moving it.
    RE::NiPoint3      startPos, startAngle;
    // It fell straight down out of the world in our game (no floor under it here): put
    // back, kept in place, and not reported until someone else speaks about it.
    bool              lost = false;
};
std::unordered_map<std::uint32_t, Tracked> g_objects;  // by our reference id
clock::time_point g_scanAt{};

// Items other players dropped: (owner, their id) -> our copy's id; 0 while being placed.
std::unordered_map<std::uint64_t, std::uint32_t> g_copyOf;
std::unordered_map<std::uint64_t, int>           g_copyTries;
std::unordered_map<std::uint64_t, ObjectState>   g_wanted;  // where a copy being placed has to go
// Items other players dropped too far from us to place a copy now: placed when we get there.
std::unordered_map<std::uint64_t, ObjectState>   g_later;
std::unordered_set<std::uint64_t>                g_unknownLogged;
// Items of the world we took into our inventory this session (the others switched theirs
// off). One that shows up in our world again is one we dropped.
std::unordered_set<std::uint32_t>                g_tookFromWorld;
// Items of the world another player took, which we switched off here: by id, who took them.
// When that player drops one again its reports switch ours back on.
std::unordered_map<std::uint32_t, PlayerId>      g_switchedOff;
// Items of the world another player took while their place wasn't loaded here (we were
// elsewhere, or on a loading screen): switched off once it loads. By id, who took them.
std::unordered_map<std::uint32_t, PlayerId>      g_goneLater;
void switchOffTaken(RE::TESObjectREFR* ref, PlayerId owner, bool late);  // below
int                                              g_worldDropLogs = 0;

std::uint64_t g_reads = 0, g_movesSent = 0, g_restsSent = 0, g_goneSent = 0;
std::uint64_t g_movesGot = 0, g_restsGot = 0, g_calls = 0, g_refused = 0, g_copiesPlaced = 0;
int           g_moveLogs = 0, g_applyLogs = 0;
clock::time_point g_summaryAt{};
bool          g_cellProblem = false;

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;

// The host's world is the one everyone sees (object_host_world).
clock::time_point g_sessionAt{};   // when this session's first look happened
clock::time_point g_loadAt{};      // when our character last arrived somewhere (door, fast travel, load)
RE::TESObjectCELL* g_lastCell = nullptr;
RE::NiPoint3      g_lastPos;
// Guest: where the host says an object lies that our game hasn't loaded yet (by its id).
std::unordered_map<std::uint32_t, ObjectState> g_pendingRest;
bool g_weHost = false;  // set by sample(); the scan widens for the host
// Guest: items of our own game from before the session that we hid, to show again after it.
std::vector<std::uint32_t> g_hiddenOwn;
std::uint64_t g_baselineSent = 0, g_baselineSame = 0, g_baselineMoved = 0, g_pickupsSent = 0, g_pickupsGot = 0;
int           g_hideLogs = 0;

// The object our own character is carrying (holding the grab key), 0 when none. Second
// Steam test: a carried object that was held still was reported "at rest", so the other
// PC let go of its copy, which fell, and it jumped back up at the next step.
std::uint32_t carriedByUs(RE::PlayerCharacter* player) {
    static const bool handles = [] {
        const auto lookup = RE::ID::BSPointerHandle::BSPointerHandleManagerInterface::GetSmartPointer;
        return crash_log::knowsId(lookup.id()) && rtti::inGameImage(lookup.address());
    }();
    if (!handles) return 0;
    RE::ObjectRefHandle held;
    if (!rtti::copyBytes(reinterpret_cast<const char*>(player) + offsetof(RE::PlayerCharacter, grabbedObject), &held, sizeof(held)))
        return 0;
    if (!held) return 0;
    const auto ref = held.get();
    return ref ? ref->GetFormID() : 0;
}
std::uint32_t g_carried = 0;
std::atomic<bool> g_carrying{false};  // for the session thread: read our objects every tick while we carry one
int           g_carryLogs = 0;

// Bodies someone carries (holding the grab key on a dead actor). Nick, Dec 20: "When you
// pick up a body by holding E and carry it around ... they need to be synced up just like
// items in the world." A body is not a loose object of the scan (it is an actor and its
// ragdoll moves bone by bone), so it has its own small path: the carrier reports where the
// body's centre bone is, many times a second while carrying and until it settles after
// being let go, then once where it came to rest. The others move their own body of the
// same actor so that its centre bone lands there. Sent as ObjectState with base 0
// (kBodyBase) and ref = the HOST's id of the actor (npcs::hostIdOf / ourIdOf translate
// for actors the host's game created while playing).
constexpr std::uint32_t kBodyBase = 0;
std::atomic<bool> g_bodyOn{true};
std::atomic<int>  g_bodyMove{0};   // 0 auto, 1 glide, 2 place
// auto: gliding was seen not to move a body. Both PCs saw that in both Dec 20 tests, so auto
// puts bodies from the start (body_move = glide still tries gliding).
bool              g_glideFails = true;
struct Body {
    RE::NiPointer<RE::TESObjectREFR> ref;
    // We carry it, or carried it and it is still settling: ours to report.
    bool              ours = false;
    RE::NiPoint3      last;
    Vec3              vel;
    clock::time_point readAt{}, stillSince{}, letGoAt{};
    bool              noIdLogged = false;
    // Host: it died a moment ago and is falling; told like a body someone let go of (bodyFell).
    clock::time_point fellAt{};
    // Another player's reports move it here.
    clock::time_point drivenAt{}, calledAt{};
    PlayerId          drivenBy = kNoPlayer;
    // Where its carrier last said it is and how fast it moves there: ours is steered after
    // it every frame (followBody). aimAt unset: nobody carries it.
    Vec3              aim, aimVel;
    clock::time_point aimAt{}, followSince{};
    int               followFrames = 0, followPuts = 0, followSlowPuts = 0;
    bool              followsFall = false;  // what it follows is a body falling dead, not a carried one
    float             followGapSum = 0.f, followGapWorst = 0.f;
    bool              glided = false;
    clock::time_point checkAt{};
    RE::NiPoint3      checkFrom;
    // Where its mover said it came to rest, checked once more a moment later.
    bool              restCheck = false;
    int               restTries = 0;
    clock::time_point restAt{};
    Vec3              restPos;
    // Their "put down" came while ours had no 3D (it was being moved): done once it has.
    bool              restWaiting = false;
    clock::time_point restWaitUntil{};
    // Our last call that put it somewhere; while it has no 3D after one, it is reloading.
    clock::time_point placedAt{};
    bool              reloaded = false;
};
std::unordered_map<std::uint32_t, Body> g_bodies;  // by our reference id
// ObjectState.count of a body report that is the host's word on where its body lies (not a
// carry): the host tells the bodies around the players every few seconds, so a body that
// fell, was blown away or was moved while a guest was loading lies the same everywhere.
constexpr std::uint16_t kBodyLies = 1;
// ObjectState.count of the reports about a body that died a moment ago and is falling (the
// host's bodyFell), up to and with the one that says where it came to rest.
constexpr std::uint16_t kBodyFalls = 2;
constexpr float         kLieSlack = 0.4f * kUnitsPerMeter;  // closer than this counts as the same place
struct Lying {
    RE::NiPoint3      last, told;
    clock::time_point lookAt{}, toldAt{}, stillSince{};
    bool              everTold = false;
};
std::unordered_map<std::uint32_t, Lying> g_lying;  // host: bodies around the players, by our id
clock::time_point g_lieScanAt{};
std::uint64_t     g_liesSent = 0, g_liesGot = 0, g_liesMoved = 0;
int               g_lieLogs = 0;
std::uint64_t g_bodyMovesSent = 0, g_bodyRestsSent = 0, g_bodyMovesGot = 0, g_bodyRestsGot = 0, g_bodyCalls = 0;
int           g_bodyLogs = 0, g_fallLogs = 0;
std::uint64_t g_fallsTold = 0;
std::atomic<bool> g_falling{false};  // host: a body that died a moment ago is still being told as it falls

RE::Actor* deadActor(RE::TESObjectREFR* ref) {
    auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
    if (!actor || actor == RE::PlayerCharacter::GetSingleton() || actor->IsDeleted()) return nullptr;
    return (actor->lifeState == 1 || actor->lifeState == 2) ? actor : nullptr;  // dying, dead
}

// The point of a body everyone compares: its centre bone (the ragdoll moves the bones, and
// the actor's own position need not follow them), else its root.
bool bodyPoint(RE::Actor* actor, RE::NiPoint3& out) {
    auto* root = actor->Get3D();
    if (!root) return false;
    static const RE::BSFixedString kBones[] = {"COM", "Pelvis", "Root"};
    for (const auto& name : kBones)
        if (auto* node = root->GetObjectByName(name)) {
            out = node->world.translate;
            return true;
        }
    out = root->world.translate;
    return true;
}

float gapOf(const RE::NiPoint3& a, const RE::NiPoint3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

std::string bodyName(RE::TESObjectREFR* ref) {
    const auto* base = ref ? ref->GetObjectReference() : nullptr;
    const auto name = base ? RE::TESFullName::GetFullName(*base) : std::string_view{};
    return name.empty() ? std::string("a body") : std::format("{}'s body", name);
}

// Moving a ragdoll through its physics. Dec 21 test (both logs): neither SetPosition nor
// MoveTo nor switching the body off and on moved a dead raider at all: after three tries
// on the host and two on the guest it lay exactly 2.1 m off each time, and the bodies the
// host's npc sync "moved" lay the same 4.0 m, 1.2 m and 5.4 m off a minute later. A dead
// actor's bones are rigid bodies in the physics world and the reference follows them, not
// the other way round. So every bone's physics body is put somewhere else by the same
// offset, the game's own way (bhkNPCollisionObject::SetTransform), which carries the whole
// ragdoll there as it lies.
bool shiftKnown() {
    static const bool known = [] {
        const auto get = RE::ID::bhkNPCollisionObject::GetTransform;
        const auto set = RE::ID::bhkNPCollisionObject::SetTransform;
        const auto kind = RE::Ni_RTTI::bhkNPCollisionObject;
        const bool ok = crash_log::knowsId(get.id()) && rtti::inGameImage(get.address()) && crash_log::knowsId(set.id()) &&
                        rtti::inGameImage(set.address()) && crash_log::knowsId(kind.id()) && rtti::inGameImage(kind.address());
        LOG_I(Sync, "objects: bodies are moved {}", ok ? "through their physics (each bone's body)"
                                                       : "with the game's script calls: the Address Library lacks the physics "
                                                         "calls (ids " + std::to_string(get.id()) + ", " +
                                                             std::to_string(set.id()) + ")");
        return ok;
    }();
    return known;
}

int shiftTree(RE::NiAVObject* obj, const RE::hkVector4f& by, int depth) {
    if (!obj || depth > 80) return 0;
    int moved = 0;
    if (auto* co = obj->collisionObject.get())
        if (auto* body = netimmerse_cast<RE::bhkNPCollisionObject*>(co)) {
            RE::hkTransformf t;
            if (body->GetTransform(t)) {
                t.m_translation += by;
                if (body->SetTransform(t)) ++moved;
            }
        }
    if (auto* node = obj->IsNode())
        for (auto& child : node->children) moved += shiftTree(child.get(), by, depth + 1);
    return moved;
}

std::uint64_t g_shifts = 0, g_shiftNone = 0;
int           g_shiftLogs = 0;

// Moves a body so that its centre bone is at `want`. How many physics bodies moved (0: none,
// the caller falls back on the script calls).
int shiftBody(RE::Actor* actor, const RE::NiPoint3& want) {
    if (!shiftKnown()) return 0;
    auto* root = actor->Get3D();
    RE::NiPoint3 at;
    if (!root || !bodyPoint(actor, at)) return 0;
    const RE::NiPoint3 d{want.x - at.x, want.y - at.y, want.z + 3.f - at.z};
    const RE::hkVector4f by(d.x * RE::BS_TO_HK_SCALE, d.y * RE::BS_TO_HK_SCALE, d.z * RE::BS_TO_HK_SCALE, 0.f);
    const int moved = shiftTree(root, by, 0);
    if (moved > 0) {
        ++g_shifts;
        // The reference goes along, so what is near it (looting, the next look) agrees.
        actor->data.location.x += d.x;
        actor->data.location.y += d.y;
        actor->data.location.z += d.z;
    } else {
        ++g_shiftNone;
    }
    if (g_shiftLogs < 30 && (moved == 0 || g_shifts <= 3)) {
        ++g_shiftLogs;
        LOG_I(Sync, "objects: {} ({:08X}) moved {:.1f} m through its physics: {} bone bodies moved{}", bodyName(actor),
              actor->GetFormID(), gapOf(want, at) / kUnitsPerMeter, moved,
              moved == 0 ? " (it has none: the script calls are used instead)" : "");
    }
    return moved;
}

// Put a body where its mover's centre bone is: through its physics (above), else as
// before with the game's MoveTo at an offset from our own character. `reload`: also
// switched off and on, which loads it anew where its reference is (the last try).
bool putBody(RE::Actor* actor, Body& b, const RE::NiPoint3& want, clock::time_point now, bool reload = false) {
    if (!actor->Get3D()) return false;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return false;
    b.placedAt = now;
    if (!reload && shiftBody(actor, want) > 0) {
        ++g_bodyCalls;
        return true;
    }
    if (reload) {
        g_bodyCalls += 3;
        scriptSetPosition(actor, want.x, want.y, want.z + 15.f);
        scriptEnable(actor, false);
        b.reloaded = true;
        return scriptEnable(actor, true);
    }
    ++g_bodyCalls;
    const auto at = player->GetPosition();
    return scriptMoveNear(actor, player, want.x - at.x, want.y - at.y, want.z + 15.f - at.z);
}

// Following a carried body smoothly. Nick, Dec 21 (build b41040d): the carried body "was in
// sync better", but "still looking glitchy". It was put at its carrier's place only when a
// report found it more than 10 cm off, and between two puts our own physics let it fall,
// faster each time (a put moves it and leaves its speed alone): it sank and snapped back
// up many times a second. So ours is steered instead: every frame every bone's physics
// body gets the speed its carrier's body has, plus what closes the gap that is left
// within a few frames. Gravity can't build up, nothing jumps, and it is only put there
// outright when it is too far to catch up (the pick-up, a throw, a lost second).
std::atomic<bool> g_followFails{false};
std::uint64_t     g_followFrames = 0, g_followPuts = 0;

bool followKnown() {
    static const bool known = [] {
        const REL::ID ids[] = {RE::ID::bhkNPCollisionObject::GetBodyId, RE::ID::hknpBSWorld::SetBodyLinearVelocity,
                               RE::ID::TESObjectCELL::GetbhkWorld, RE::ID::BSSpinLock::BSReadWriteLock::lock_write};
        bool ok = true;
        std::string missing;
        for (const auto& id : ids)
            if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
                ok = false;
                missing += (missing.empty() ? "" : ", ") + std::to_string(id.id());
            }
        if (ok)
            LOG_I(Sync, "objects: a carried body follows its carrier through its physics speed, every frame");
        else
            LOG_I(Sync, "objects: a carried body is put at its carrier's place at each report: the Address Library lacks "
                        "the calls to steer it (ids {})",
                  missing);
        return ok;
    }();
    return known;
}

bool followOn() { return g_bodyMove.load() == 0 && !g_followFails.load() && shiftKnown() && followKnown(); }

// The physics world the actor's cell is simulated in.
RE::hknpBSWorld* worldOf(RE::Actor* actor) {
    auto* cell = actor->parentCell;
    auto* world = cell ? cell->GetbhkWorld() : nullptr;
    return world ? world->m_worldNP.get() : nullptr;
}

// Gives every bone's physics body of the tree that speed (physics units). Only bodies that
// are in `world` by their own record too. How many were set.
int steerTree(RE::NiAVObject* obj, RE::hknpBSWorld* world, const RE::hkVector4f& speed, int depth) {
    if (!obj || depth > 80) return 0;
    int set = 0;
    if (auto* co = obj->collisionObject.get())
        if (auto* body = netimmerse_cast<RE::bhkNPCollisionObject*>(co)) {
            auto* system = body->system.get();
            auto* instance = system ? system->systemInstance.get() : nullptr;
            if (instance && instance->m_world.get() == world) {
                RE::hknpBodyId id;
                id.m_value = 0x7FFFFFFF;
                body->GetBodyId(id);
                if (id.m_value < 0x7FFFFFFF) {
                    world->SetBodyLinearVelocity(id, speed);
                    ++set;
                }
            }
        }
    if (auto* node = obj->IsNode())
        for (auto& child : node->children) set += steerTree(child.get(), world, speed, depth + 1);
    return set;
}

int steerBody(RE::Actor* actor, const Vec3& unitsPerSecond) {
    auto* root = actor->Get3D();
    auto* world = worldOf(actor);
    if (!root || !world) return 0;
    const RE::hkVector4f speed(unitsPerSecond.x * RE::BS_TO_HK_SCALE, unitsPerSecond.y * RE::BS_TO_HK_SCALE,
                               unitsPerSecond.z * RE::BS_TO_HK_SCALE, 0.f);
    // The game's own lock on the physics world (the same thread may take it again inside).
    world->m_worldLock.lock_write();
    const int set = steerTree(root, world, speed, 0);
    world->m_worldLock.unlock_write();
    return set;
}

void followDone(Body& b, clock::time_point now, const char* why) {
    if (b.aimAt == clock::time_point{}) return;
    b.aimAt = {};
    if (b.followFrames > 0 && (b.followsFall ? g_fallLogs < 120 : g_bodyLogs < 60)) {
        ++(b.followsFall ? g_fallLogs : g_bodyLogs);
        LOG_I(Sync, "objects: {} followed {} for {:.1f} s ({}): {} frames, on average {:.0f} cm from the {}'s, "
                    "at worst {:.0f} cm, put there outright {} times",
              bodyName(b.ref.get()), b.followsFall ? "the host's as it fell" : "its carrier",
              std::chrono::duration<float>(now - b.followSince).count(), why, b.followFrames,
              b.followGapSum / static_cast<float>(b.followFrames) / kUnitsPerMeter * 100.f, b.followsFall ? "host" : "carrier",
              b.followGapWorst / kUnitsPerMeter * 100.f, b.followPuts);
    }
    b.followFrames = 0;
}

// One frame of following (see above). `dt`: this frame's length in seconds.
void followBody(RE::Actor* actor, Body& b, clock::time_point now, float dt) {
    RE::NiPoint3 own;
    if (!bodyPoint(actor, own)) return;
    // Where the carrier's is by now: its last word, carried on a little at its speed.
    const float age = std::min(std::chrono::duration<float>(now - b.aimAt).count(), 0.1f);
    const RE::NiPoint3 want{b.aim.x + b.aimVel.x * age, b.aim.y + b.aimVel.y * age, b.aim.z + b.aimVel.z * age};
    const float gap = gapOf(want, own);
    const float speed = std::sqrt(b.aimVel.x * b.aimVel.x + b.aimVel.y * b.aimVel.y + b.aimVel.z * b.aimVel.z);
    Vec3 v = b.aimVel;
    constexpr float kFar = 1.2f * kUnitsPerMeter;
    if (gap > kFar && now - b.calledAt >= std::chrono::milliseconds(100)) {
        // Too far to catch up without rushing: put there (and not again before it shows).
        b.calledAt = now;
        putBody(actor, b, want, now);
        ++b.followPuts;
        ++g_followPuts;
        // Far behind a carrier that only walks: steering isn't moving it. (Not judged by a
        // body falling dead: ours may still be playing its own death and can't be steered yet.)
        if (!b.followsFall && speed < 4.f * kUnitsPerMeter && ++b.followSlowPuts > 8) {
            g_followFails = true;
            LOG_W(Sync, "objects: steering {} ({:08X}) through its physics speed left it {:.1f} m behind a slow carrier 9 "
                        "times; bodies are put at each report again from now on",
                  bodyName(actor), actor->GetFormID(), gap / kUnitsPerMeter);
        }
    } else if (gap <= kFar) {
        // Close the gap within a few frames (never more than 60% of it in one).
        const float pull = std::min(12.f, 0.6f / dt);
        Vec3 c{(want.x - own.x) * pull, (want.y - own.y) * pull, (want.z - own.z) * pull};
        v = {v.x + c.x, v.y + c.y, v.z + c.z};
    }
    constexpr float kTop = 40.f * kUnitsPerMeter;
    if (const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); len > kTop) {
        const float f = kTop / len;
        v = {v.x * f, v.y * f, v.z * f};
    }
    if (steerBody(actor, v) == 0) {
        // No physics body to steer (it has none, or sits in another physics world): as before.
        if (gap > 0.1f * kUnitsPerMeter && now - b.calledAt >= std::chrono::milliseconds(45)) {
            b.calledAt = now;
            putBody(actor, b, want, now);
        }
        return;
    }
    ++b.followFrames;
    ++g_followFrames;
    b.followGapSum += gap;
    b.followGapWorst = std::max(b.followGapWorst, gap);
}

std::uint64_t key(PlayerId owner, std::uint32_t ref) { return (static_cast<std::uint64_t>(owner) << 32) | ref; }

// Dropped items are logged at Info, not under the shared move-log budget (Dec 20 test: the
// host's ".38 Round" drop left no line, the tires had used that budget up).
int g_dropLogs = 0;
constexpr int kDropLogs = 300;

// How many of the item one reference holds (a dropped pile of ammo is one reference with a
// count). The game's ExtraCount keeps it as a 16-bit number right after the 0x18-byte
// BSExtraData header. 1 when there is none or it can't be read.
std::uint16_t stackOf(RE::TESObjectREFR* ref) {
    if (!ref || !ref->extraList) return 1;
    const auto* extra = ref->extraList->GetByType(RE::EXTRA_DATA_TYPE::kCount);
    if (!extra) return 1;
    std::int16_t n = 1;
    if (!rtti::copyBytes(reinterpret_cast<const char*>(extra) + 0x18, &n, sizeof(n))) return 1;
    return n > 1 ? static_cast<std::uint16_t>(n) : std::uint16_t{1};
}

// Make a copy we placed hold that many, like the pile it copies. False when it can't.
bool setStack(RE::TESObjectREFR* ref, std::uint16_t count) {
    if (!ref || count <= 1) return true;
    static const bool known = [] {
        const auto id = RE::ID::ExtraDataList::SetCount;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok) LOG_W(Sync, "objects: the Address Library has no item count call (id {}); copies of dropped piles hold 1", id.id());
        return ok;
    }();
    if (!known || !ref->extraList) return false;
    ref->extraList->SetCount(static_cast<std::int16_t>((std::min)(count, std::uint16_t{32767})));
    return stackOf(ref) == count;
}

// The kinds of thing physics throws around: items and movable statics.
bool looseKind(const RE::TESForm* base) {
    using F = RE::ENUM_FORM_ID;
    return base && base->Is(F::kMISC, F::kWEAP, F::kARMO, F::kAMMO, F::kALCH, F::kBOOK, F::kNOTE, F::kKEYM, F::kMSTT);
}

std::string nameOf(std::uint32_t base) {
    auto* form = RE::TESForm::GetFormByID(base);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("record {:08X}", base) : std::format("{}, record {:08X}", name, base);
}

// The game's own lock on a cell's reference list (BSSpinLock: owning thread, then a count),
// taken the way the game takes it, but without waiting: if another thread holds it, the
// cell is looked at on the next scan instead.
struct RawLock {
    std::uint32_t              owner;
    std::atomic<std::uint32_t> count;
};
static_assert(sizeof(RawLock) == sizeof(RE::BSSpinLock));

bool tryLock(RE::BSSpinLock& lock) {
    auto& raw = reinterpret_cast<RawLock&>(lock);
    const auto me = REX::W32::GetCurrentThreadId();
    if (raw.owner == me) {
        ++raw.count;
        return true;
    }
    std::uint32_t expected = 0;
    if (!raw.count.compare_exchange_strong(expected, 1)) return false;
    raw.owner = me;
    return true;
}

// Every two seconds: which loose objects are around us.
void scan(clock::time_point now, RE::PlayerCharacter* player) {
    const auto here = player->GetPosition();
    const float range = g_range.load();
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    const auto addCell = [&](RE::TESObjectCELL* c) {
        if (c && std::find(cells.begin(), cells.end(), c) == cells.end() && cells.size() < 12) cells.push_back(c);
    };
    // Outdoors the world is cut into cells: the ones the actors around us stand in cover
    // what is near.
    for (const auto id : anim_drive::liveActors(3000)) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (auto* actor = form ? form->As<RE::Actor>() : nullptr) addCell(actor->parentCell);
    }
    // The host speaks for the whole shared world, so it also watches what lies around the
    // other players, not only around itself (fifth Steam test: the guest stood at the
    // workbench, the host by the cellar; the host never said where the ball there lay, so
    // the guest picking it up was not passed on and the ball was in two places).
    std::vector<RE::NiPoint3> centres{here};
    for (const auto& s : Puppets::get().standIns()) {
        addCell(s.actor->parentCell);
        if (g_weHost && g_hostWorld) centres.push_back(s.actor->GetPosition());
    }

    struct Found {
        RE::NiPointer<RE::TESObjectREFR> ref;
        std::uint32_t base;
        float         dist;
    };
    std::vector<Found> found;
    // Cells the game was busy with: what we watch in them is not forgotten on this scan
    // (it was, and a bobblehead the host picked up then was never told; Dec 21 test).
    std::vector<RE::TESObjectCELL*> busyCells;
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) {
            busyCells.push_back(cell);
            continue;
        }
        const auto count = cell->references.size();
        if (count > 200000) {  // not a list: this build of the game lays a cell out differently
            if (!g_cellProblem) LOG_W(Sync, "objects: a cell reports {} references; object sync can't read cells here", count);
            g_cellProblem = true;
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || ref == player || ref->IsDeleted() || ref->IsDisabled() || ref->Is(RE::ENUM_FORM_ID::kACHR)) continue;
            auto* base = ref->GetObjectReference();
            if (!looseKind(base) || !ref->Get3D()) continue;
            // Our copy of a grenade another player threw is that throw, not a loose item.
            if (throwables::isCopy(ref->GetFormID())) continue;
            // Built in a settlement while playing: the workshop sync places and moves those.
            if (ref->GetFormID() >= 0xFF000000u && workshop::tied(ref)) continue;
            const auto p = ref->GetPosition();
            float d = 1e30f;
            for (const auto& c : centres)
                d = (std::min)(d, std::sqrt((p.x - c.x) * (p.x - c.x) + (p.y - c.y) * (p.y - c.y) + (p.z - c.z) * (p.z - c.z)));
            if (d <= range) found.push_back({r, base->GetFormID(), d});
        }
        cell->spinLock.unlock();
    }
    const auto limit = static_cast<std::size_t>((std::max)(g_max.load(), 10));
    if (found.size() > limit) {
        std::partial_sort(found.begin(), found.begin() + static_cast<std::ptrdiff_t>(limit), found.end(),
                          [](const Found& a, const Found& b) { return a.dist < b.dist; });
        found.resize(limit);
    }
    std::unordered_set<std::uint32_t> ids;
    for (auto& f : found) {
        const auto id = f.ref->GetFormID();
        ids.insert(id);
        auto [it, isNew] = g_objects.try_emplace(id);
        if (!isNew) continue;
        auto& t = it->second;
        t.ref = std::move(f.ref);
        t.base = f.base;
        t.firstSeen = now;
        if (auto* node = t.ref->Get3D()) t.pos = node->world.translate;
        t.angle = t.ref->data.angle;
        t.readAt = now;
        // Dropped by us just now, or lying there since before the session? An item we drop
        // appears next to us, well into the session and not right after arriving somewhere.
        const auto fp = t.ref->GetPosition();
        const float fromUs = std::sqrt((fp.x - here.x) * (fp.x - here.x) + (fp.y - here.y) * (fp.y - here.y) +
                                       (fp.z - here.z) * (fp.z - here.z));
        t.ourDrop = id >= 0xFF000000u && fromUs <= 15.f * kUnitsPerMeter && g_sessionAt != clock::time_point{} &&
                    now - g_sessionAt > std::chrono::seconds(6) && now - g_loadAt > std::chrono::seconds(6);
        // An item of the world we took earlier, back in the world: we dropped it. Ours to
        // tell, wherever the host is, and right away.
        if (id < 0xFF000000u && g_tookFromWorld.erase(id)) {
            t.ourDrop = true;
            t.worldDrop = true;
            t.inHand = true;
            if (g_worldDropLogs < 120) {
                ++g_worldDropLogs;
                LOG_I(Sync, "objects: {:08X} ({}), which we took from the world, lies in the world again ({:.0f} m from us): "
                            "we dropped it; telling the others",
                      id, nameOf(t.base), fromUs / kUnitsPerMeter);
            }
        }
    }
    // Out of range and of no interest anymore. Ones in use (moving, driven, a copy) stay.
    for (auto it = g_objects.begin(); it != g_objects.end();) {
        const auto& t = it->second;
        const bool unread = t.ref && std::find(busyCells.begin(), busyCells.end(), t.ref->parentCell) != busyCells.end();
        const bool busy = unread || t.moving || t.copyOf != kNoPlayer ||
                          (t.drivenAt != clock::time_point{} && now - t.drivenAt < std::chrono::seconds(5));
        it = (!ids.count(it->first) && !busy) ? g_objects.erase(it) : std::next(it);
    }
}

ObjectState stateOf(std::uint32_t id, const Tracked& t) {
    ObjectState o;
    o.ref = id;
    o.base = t.base;
    o.pos = {t.pos.x, t.pos.y, t.pos.z};
    o.angle = {t.angle.x, t.angle.y, t.angle.z};
    o.vel = t.vel;
    if (id >= 0xFF000000u && t.ref) o.count = stackOf(t.ref.get());
    // Our copy of another player's dropped item is told as THEIR item: the others know it
    // by the dropper's id, not by ours (Dec 20 test: the host carried its copy of the
    // guest's dropped food; the guest took the host's copy id for a new item, placed one
    // more, and saw two).
    if (t.copyOf != kNoPlayer && t.copyRef) {
        o.ref = t.copyRef;
        o.itemOf = t.copyOf;
    }
    return o;
}

// Our reference for an object another player reports, 0 when we have none (yet).
std::uint32_t resolve(const ObjectState& said, clock::time_point now, PlayerId we) {
    // Whose id it is: the sender's own, or (a copy the sender moves) the player who dropped
    // the item. From here on `o.owner` means that player.
    ObjectState o = said;
    if (said.itemOf != kNoPlayer) o.owner = said.itemOf;
    if (o.owner == we) {
        // Our own dropped item, moved by someone through their copy of it: ours moves. If
        // ours is gone (we picked it up meanwhile) nothing is placed: they hear it is gone.
        auto* form = RE::TESForm::GetFormByID(o.ref);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        auto* base = ref ? ref->GetObjectReference() : nullptr;
        const bool there = ref && base && base->GetFormID() == o.base && !ref->IsDeleted() && !ref->IsDisabled();
        if (g_dropLogs < kDropLogs && g_unknownLogged.size() < 400 && g_unknownLogged.insert(key(said.owner, o.ref) ^ (1ull << 63)).second) {
            ++g_dropLogs;
            LOG_I(Sync, "objects: player {} moves its copy of our {:08X} ({}); {}", static_cast<int>(said.owner), o.ref,
                  nameOf(o.base), there ? "ours follows" : "ours is gone here, so nothing is placed");
        }
        return there ? o.ref : 0;
    }
    const auto k = key(o.owner, o.ref);
    if (const auto it = g_copyOf.find(k); it != g_copyOf.end()) {
        if (!it->second) {
            g_wanted[k] = o;  // still being placed: remember the newest place
            return 0;
        }
        // Still the same thing? The game hands out the ids of items made while playing again
        // once the old one is gone (Dec 20 test: an id that had been a dropped .38 pile was a
        // bullet 9 s later). A copy that is gone here, or holds another record, belonged to
        // an earlier item under that id: this one gets a copy of its own.
        auto* had = RE::TESForm::GetFormByID(it->second);
        auto* hadRef = had ? had->As<RE::TESObjectREFR>() : nullptr;
        auto* hadBase = hadRef ? hadRef->GetObjectReference() : nullptr;
        const bool same = hadRef && hadBase && hadBase->GetFormID() == o.base && !hadRef->IsDeleted() &&
                          (o.ref < 0xFF000000u || !hadRef->IsDisabled());
        if (same) return it->second;
        if (g_dropLogs < kDropLogs) {
            ++g_dropLogs;
            LOG_I(Sync, "objects: player {}'s {:08X} ({}) is a new item under an id we knew; our old {:08X} is {}; looking again",
                  static_cast<int>(o.owner), o.ref, nameOf(o.base), it->second, hadRef ? "something else now" : "gone");
        }
        if (const auto t = g_objects.find(it->second); t != g_objects.end() && t->second.copyOf == o.owner &&
                                                       t->second.copyRef == o.ref)
            g_objects.erase(t);
        g_copyOf.erase(it);
        g_copyTries.erase(k);
    }
    // The same id with the same record behind it is the same object: it was in the save.
    auto* form = RE::TESForm::GetFormByID(o.ref);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (ref && base && base->GetFormID() == o.base && !ref->IsDeleted()) {
        bool ourCopy = false;
        if (const auto t = g_objects.find(o.ref); t != g_objects.end()) ourCopy = t->second.copyOf != kNoPlayer;
        if (!ourCopy) {
            g_copyOf[k] = o.ref;
            // One we hid as "only in our own game" and the host has after all: back it comes.
            if (const auto h = std::find(g_hiddenOwn.begin(), g_hiddenOwn.end(), o.ref); h != g_hiddenOwn.end()) {
                g_hiddenOwn.erase(h);
                scriptEnable(ref, true);
                LOG_I(Sync, "objects: {:08X} ({}) is in player {}'s game too; shown again", o.ref, nameOf(o.base),
                      static_cast<int>(o.owner));
            }
            return o.ref;
        }
    }
    // An item both games made by themselves (a quest puts the same three things next to
    // the start of every new game): no shared id, but the same record at the same place.
    if (o.ref >= 0xFF000000u) {
        for (auto& [ourId, t] : g_objects) {
            if (ourId < 0xFF000000u || t.base != o.base || t.copyOf != kNoPlayer || t.hostHas || t.ourDrop) continue;
            const float off = std::fabs(t.pos.x - o.pos.x) + std::fabs(t.pos.y - o.pos.y) + std::fabs(t.pos.z - o.pos.z);
            if (off > 150.f) continue;
            t.hostHas = true;
            g_copyOf[k] = ourId;
            LOG_I(Sync, "objects: player {}'s {:08X} ({}) lies where our own {:08X} of the same kind lies; taken as the same object",
                  static_cast<int>(o.owner), o.ref, nameOf(o.base), ourId);
            return ourId;
        }
    }
    if (o.ref < 0xFF000000u || !g_copies) {
        if (g_unknownLogged.size() < 200 && g_unknownLogged.insert(k).second)
            LOG_I(Sync, "objects: player {} moves {:08X} ({}); our game has {} under that id, so it is not shown here{}",
                  static_cast<int>(o.owner), o.ref, nameOf(o.base), ref ? "something else" : "nothing",
                  o.ref >= 0xFF000000u ? " (object_copies = 0)" : "");
        return 0;
    }
    // An item that player dropped while playing: place one of the same record. Only near
    // us: far away (or in another area, whose coordinates mean something else here) it
    // waits until we come by.
    if (auto* self = RE::PlayerCharacter::GetSingleton()) {
        const auto here = self->GetPosition();
        const float away = std::fabs(here.x - o.pos.x) + std::fabs(here.y - o.pos.y) + std::fabs(here.z - o.pos.z);
        if (away > 120.f * kUnitsPerMeter) {
            if (g_later.size() < 2000 && !g_later.count(k) && g_dropLogs < kDropLogs) {
                ++g_dropLogs;
                LOG_I(Sync, "objects: player {} dropped {:08X} ({}) {:.0f} m from us; a copy is placed when we come near",
                      static_cast<int>(o.owner), o.ref, nameOf(o.base), away / kUnitsPerMeter);
            }
            if (g_later.size() < 2000) g_later[k] = o;
            return 0;
        }
    }
    g_later.erase(k);
    int& tries = g_copyTries[k];
    if (tries >= 3) return 0;
    ++tries;
    // Straight through the engine first, where theirs lies (the script call is refused for
    // everything that isn't an actor: fifth Steam test, a dropped outfit never showed).
    if (auto* cell = RE::PlayerCharacter::GetSingleton() ? RE::PlayerCharacter::GetSingleton()->parentCell : nullptr) {
        const RE::NiPoint3 at{o.pos.x, o.pos.y, o.pos.z}, turned{o.angle.x, o.angle.y, o.angle.z};
        if (const auto placed = placeObjectAt(o.base, at, turned)) {
            g_copyOf[k] = placed;
            g_copyTries.erase(k);
            ++g_copiesPlaced;
            auto& t = g_objects[placed];
            auto* placedForm = RE::TESForm::GetFormByID(placed);
            t.ref = RE::NiPointer<RE::TESObjectREFR>(placedForm ? placedForm->As<RE::TESObjectREFR>() : nullptr);
            const bool counted = setStack(t.ref.get(), o.count);
            t.base = o.base;
            t.firstSeen = now;
            t.copyOf = o.owner;
            t.copyRef = o.ref;
            t.drivenAt = now;
            t.drivenBy = o.owner;
            LOG_I(Sync, "objects: player {} dropped {:08X} ({}{}); our copy is {:08X}, placed by the engine at ({:.0f}, {:.0f}, "
                        "{:.0f}) in cell {:08X}{}{}",
                  static_cast<int>(o.owner), o.ref, nameOf(o.base), o.count > 1 ? std::format(", {} of them", o.count) : "",
                  placed, o.pos.x, o.pos.y, o.pos.z, cell->GetFormID(), t.ref && t.ref->Get3D() ? "" : "; no 3D yet",
                  counted ? "" : "; its count could NOT be set, it holds 1");
            return placed;
        }
        LOG_W(Sync, "objects: the engine placed no copy of player {}'s {:08X} ({}); trying the script call (try {})",
              static_cast<int>(o.owner), o.ref, nameOf(o.base), tries);
    }
    g_copyOf[k] = 0;  // being placed
    g_wanted[k] = o;
    const bool sent = placeObject(o.base, [k, owner = o.owner, theirs = o.ref, base = o.base, count = o.count](std::uint32_t placed) {
        if (!placed) {
            g_copyOf.erase(k);
            LOG_W(Sync, "objects: placing a copy of player {}'s {:08X} ({}) FAILED", static_cast<int>(owner), theirs, nameOf(base));
            return;
        }
        g_copyOf[k] = placed;
        g_copyTries.erase(k);
        ++g_copiesPlaced;
        auto& t = g_objects[placed];
        auto* form = RE::TESForm::GetFormByID(placed);
        t.ref = RE::NiPointer<RE::TESObjectREFR>(form ? form->As<RE::TESObjectREFR>() : nullptr);
        if (!setStack(t.ref.get(), count))
            LOG_W(Sync, "objects: our copy {:08X} of player {}'s {:08X} holds 1, not {}", placed, static_cast<int>(owner), theirs, count);
        t.base = base;
        t.firstSeen = clock::now();
        t.copyOf = owner;
        t.copyRef = theirs;
        t.drivenAt = clock::now();
        t.drivenBy = owner;
        LOG_I(Sync, "objects: player {} dropped {:08X} ({}); our copy is {:08X}", static_cast<int>(owner), theirs, nameOf(base),
              placed);
        // It appears at our feet: put it where theirs is.
        if (const auto w = g_wanted.find(k); w != g_wanted.end()) {
            const auto& o = w->second;
            if (g_place && t.ref) {
                scriptSetPosition(t.ref.get(), o.pos.x, o.pos.y, o.pos.z);
                scriptSetAngle(t.ref.get(), o.angle.x * kDegrees, o.angle.y * kDegrees, o.angle.z * kDegrees);
                g_calls += 2;
            }
            g_wanted.erase(w);
        }
    });
    if (!sent) {
        g_copyOf.erase(k);
        LOG_W(Sync, "objects: placing a copy of player {}'s {:08X} ({}) was REFUSED (try {})", static_cast<int>(o.owner), o.ref,
              nameOf(o.base), tries);
    }
    (void)now;
    return 0;
}

void removeObject(std::uint32_t id, const char* why) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted()) return;
    scriptEnable(ref, false);
    scriptDelete(ref);
    LOG_I(Sync, "objects: {:08X} removed here ({})", id, why);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncObjects;
    g_every = std::clamp(s.objectEvery, 1, 60);
    g_range = std::clamp(s.objectRangeMeters, 5.f, 150.f) * kUnitsPerMeter;
    g_max = std::clamp(s.objectMax, 10, 2000);
    g_place = s.objectPlace;
    g_hold = s.objectHold;
    g_copies = s.objectCopies;
    g_hostWorld = s.objectHostWorld;
    g_pickups = s.objectPickups;
    g_bodyOn = s.bodyCarry;
    g_bodyMove = s.bodyMove == "glide" ? 1 : s.bodyMove == "place" ? 2 : 0;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "objects: sync_objects {}, range {:.0f} m, looked at every {} ticks, at most {}, object_place {}, "
                    "object_copies {}, object_host_world {}, object_pickups {}, body_carry {}, body_move {}",
              s.syncObjects, g_range.load() / kUnitsPerMeter, g_every.load(), g_max.load(), g_place.load(), g_copies.load(),
              g_hostWorld.load(), g_pickups.load(), s.bodyCarry, s.bodyMove);
    }
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }
// What we hold in our hands is read every tick (60 times a second), so it moves on the
// other screens as it moves on ours (fifth Steam test: "maybe 60 times per second").
// Every tick (60 a second) while we carry something or a body of ours is falling.
int every() {
    return g_carrying.load(std::memory_order_relaxed) || g_falling.load(std::memory_order_relaxed)
               ? 1
               : g_every.load(std::memory_order_relaxed);
}

Report sample(PlayerId we) {
    Report out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!enabled() || g_cellProblem || !player || !player->parentCell) return out;
    static unsigned long long lastFrame = 0;
    if (main_thread::frameNumber() == lastFrame) return out;  // same moment of the game
    lastFrame = main_thread::frameNumber();
    const auto now = clock::now();
    const bool isHost = we == sessionHost();
    g_weHost = isHost;
    if (g_sessionAt == clock::time_point{}) {
        g_sessionAt = now;
        g_loadAt = now;
        LOG_I(Sync, "objects: session started for us as {}; {}", isHost ? "the host" : "a guest",
              !g_hostWorld ? "object_host_world = 0: nobody's world is preferred"
              : isHost     ? "the others are told where the loose objects around us lie"
                           : "loose objects here follow the host's world, and our own dropped items from before are hidden");
    }
    // Arriving somewhere (a door, fast travel, a load): what shows up next was lying there.
    {
        const auto here = player->GetPosition();
        const float jump = std::fabs(here.x - g_lastPos.x) + std::fabs(here.y - g_lastPos.y) + std::fabs(here.z - g_lastPos.z);
        const bool indoors = player->parentCell->IsInterior();
        if ((indoors && player->parentCell != g_lastCell) || jump > 3000.f) g_loadAt = now;
        g_lastCell = player->parentCell;
        g_lastPos = here;
    }
    if (now - g_scanAt > std::chrono::seconds(2)) {
        g_scanAt = now;
        // Items of the world others took while their place wasn't loaded here: now it is.
        for (auto it = g_goneLater.begin(); it != g_goneLater.end();) {
            auto* form = RE::TESForm::GetFormByID(it->first);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            if (!ref || !ref->Get3D()) {
                ++it;
                continue;
            }
            g_objects.erase(it->first);
            switchOffTaken(ref, it->second, true);
            it = g_goneLater.erase(it);
        }
        scan(now, player);
        // Guest: what the host said about objects that have only now loaded here.
        if (!g_pendingRest.empty()) {
            std::vector<ObjectState> due;
            for (const auto& [id, t] : g_objects)
                if (const auto p = g_pendingRest.find(id); p != g_pendingRest.end() && t.ref && t.ref->Get3D()) {
                    due.push_back(p->second);
                    g_pendingRest.erase(p);
                }
            if (!due.empty()) apply(due, true, we);
        }
        // Items dropped far from us that we have reached now.
        if (!g_later.empty()) {
            const auto here = player->GetPosition();
            std::vector<ObjectState> due;
            for (const auto& [k, o] : g_later) {
                const float away = std::fabs(here.x - o.pos.x) + std::fabs(here.y - o.pos.y) + std::fabs(here.z - o.pos.z);
                if (away <= 100.f * kUnitsPerMeter && due.size() < 8) due.push_back(o);
            }
            if (!due.empty()) apply(due, true, we);
        }
    }
    ++g_reads;
    // What we carry counts as moving for as long as we hold it, also while we stand still.
    {
        const auto carried = carriedByUs(player);
        if (carried != g_carried && g_carryLogs < 40) {
            ++g_carryLogs;
            const auto t = g_objects.find(carried ? carried : g_carried);
            auto* form = RE::TESForm::GetFormByID(carried ? carried : g_carried);
            const bool body = deadActor(form ? form->As<RE::TESObjectREFR>() : nullptr) != nullptr;
            LOG_I(Sync, "objects: our character {} {:08X} ({}){}", carried ? "picked up and carries" : "let go of",
                  carried ? carried : g_carried,
                  t != g_objects.end() ? nameOf(t->second.base) : body ? std::string("a body") : std::string("not a watched object"),
                  carried && t == g_objects.end() && !body
                      ? "; it is not among the loose objects we watch, so the others don't see it carried"
                  : carried && body && !g_bodyOn ? "; body_carry = 0, so the others don't see it carried"
                                                 : "");
        }
        g_carried = carried;
        g_carrying = carried != 0;
    }
    // A body in our hands: reported like a carried item.
    if (g_bodyOn && g_carried) {
        auto* form = RE::TESForm::GetFormByID(g_carried);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (deadActor(ref)) {
            auto& b = g_bodies[g_carried];
            if (!b.ours) {
                b.ref = RE::NiPointer<RE::TESObjectREFR>(ref);
                b.ours = true;
                b.readAt = {};
                bodyPoint(ref->As<RE::Actor>(), b.last);
                if (g_bodyLogs < 60) {
                    ++g_bodyLogs;
                    LOG_I(Sync, "objects: we carry {} ({:08X}); the others are told where it is while we do", bodyName(ref),
                          g_carried);
                }
            }
            b.letGoAt = {};
        }
    }
    for (auto it = g_bodies.begin(); it != g_bodies.end();) {
        const auto id = it->first;
        auto& b = it->second;
        auto* actor = deadActor(b.ref.get());
        const bool reloading = b.reloaded && now - b.placedAt < std::chrono::seconds(4);
        if (!actor || (actor->IsDisabled() && !reloading)) {
            it = g_bodies.erase(it);
            continue;
        }
        // Nobody has moved it for a while: no longer watched.
        if (!b.ours && !b.restCheck && !b.restWaiting && now - b.drivenAt > std::chrono::seconds(15)) {
            it = g_bodies.erase(it);
            continue;
        }
        ++it;
        // Put somewhere by us and still without 3D two seconds later: the game didn't load it
        // again by itself. Switched off and on, which loads it where its reference is.
        if (!actor->Get3D() && !b.ours && b.placedAt != clock::time_point{} && !b.reloaded &&
            now - b.placedAt > std::chrono::seconds(2) && g_place) {
            b.reloaded = true;
            b.placedAt = now;
            scriptEnable(actor, false);
            scriptEnable(actor, true);
            g_bodyCalls += 2;
            LOG_W(Sync, "objects: {} ({:08X}) has had no 3D for 2 s since we put it somewhere; switched off and on to load "
                        "it again",
                  bodyName(actor), id);
            continue;
        }
        if (b.reloaded && actor->Get3D() && now - b.placedAt > std::chrono::seconds(4)) b.reloaded = false;
        // Their "put down" that came while ours was being reloaded.
        if (b.restWaiting) {
            if (actor->Get3D() && now - b.placedAt > std::chrono::milliseconds(300)) {
                b.restWaiting = false;
                const RE::NiPoint3 want{b.restPos.x, b.restPos.y, b.restPos.z};
                RE::NiPoint3 at;
                if (bodyPoint(actor, at) && gapOf(want, at) > 0.3f * kUnitsPerMeter && g_place) putBody(actor, b, want, now);
                b.restCheck = true;
                b.restTries = 0;
                b.restAt = now + std::chrono::milliseconds(900);
                if (g_bodyLogs < 60) {
                    ++g_bodyLogs;
                    LOG_I(Sync, "objects: {} ({:08X}) has its 3D again; put where its mover put it down", bodyName(actor), id);
                }
            } else if (now > b.restWaitUntil) {
                b.restWaiting = false;
                LOG_W(Sync, "objects: {} ({:08X}) still has no 3D 8 s after its mover put it down; left as it is", bodyName(actor),
                      id);
            }
        }
        RE::NiPoint3 p;
        if (!bodyPoint(actor, p)) continue;
        // Their word on where it came to rest, looked at once more: putting a ragdoll
        // somewhere doesn't always put its centre bone there.
        if (b.restCheck && now >= b.restAt) {
            const RE::NiPoint3 want{b.restPos.x, b.restPos.y, b.restPos.z};
            const float off = gapOf(want, p);
            if (off > kUnitsPerMeter && b.restTries < 3 && g_place) {
                ++b.restTries;
                b.restAt = now + std::chrono::milliseconds(b.restTries >= 2 ? 2500 : 900);
                // Without the physics calls the last two tries load it anew at the spot. With
                // them never: Dec 21 night test, a reload put a fresh body back at its reference,
                // 5.9 and 9.0 m from where it lay, and it flickered while the guest tried to loot it.
                const bool reload = !shiftKnown() && b.restTries >= 2;
                putBody(actor, b, want, now, reload);
                if (g_bodyLogs < 60) {
                    ++g_bodyLogs;
                    LOG_I(Sync, "objects: {} ({:08X}) lies {:.1f} m from where its mover put it down; put there again (try {}{})",
                          bodyName(actor), id, off / kUnitsPerMeter, b.restTries, reload ? ", switched off and on there" : "");
                }
            } else {
                if (b.restTries > 0 && g_bodyLogs < 60) {
                    ++g_bodyLogs;
                    const auto loc = actor->GetPosition();
                    LOG_I(Sync, "objects: {} ({:08X}) lies {:.1f} m from where its mover put it down after {} tries{}; life "
                                "state {}, its reference is {:.1f} m from its centre bone",
                          bodyName(actor), id, off / kUnitsPerMeter, b.restTries,
                          off > kUnitsPerMeter ? "; left there" : "; close enough", static_cast<unsigned>(actor->lifeState),
                          gapOf(loc, p) / kUnitsPerMeter);
                }
                b.restCheck = false;
            }
        }
        if (!b.ours) continue;
        const bool carrying = id == g_carried;
        if (!carrying && b.letGoAt == clock::time_point{}) {
            b.letGoAt = now;
            b.stillSince = now;
            if (g_bodyLogs < 60) {
                ++g_bodyLogs;
                LOG_I(Sync, "objects: we let go of {} ({:08X}); reported until it settles", bodyName(actor), id);
            }
        }
        const float dt = std::chrono::duration<float>(now - b.readAt).count();
        const float moved = gapOf(p, b.last);
        if (b.readAt != clock::time_point{} && dt > 0.001f && dt < 0.5f && moved > 0.5f)
            b.vel = {(p.x - b.last.x) / dt, (p.y - b.last.y) / dt, (p.z - b.last.z) / dt};
        else if (moved <= 0.5f)
            b.vel = {};
        if (moved > 2.f) b.stillSince = now;
        b.last = p;
        b.readAt = now;
        const auto hostId = npcs::hostIdOf(id, isHost);
        if (!hostId) {
            if (!b.noIdLogged) {
                b.noIdLogged = true;
                LOG_I(Sync, "objects: {} ({:08X}) exists only in our own game (no actor of the host's is shown by it); the "
                            "others don't see it carried",
                      bodyName(actor), id);
            }
            if (!carrying) b.ours = false;
            continue;
        }
        ObjectState o;
        o.ref = hostId;
        o.base = kBodyBase;
        o.pos = {p.x, p.y, p.z};
        o.angle = {actor->data.angle.x, actor->data.angle.y, actor->data.angle.z};
        o.vel = b.vel;
        if (b.fellAt != clock::time_point{}) o.count = kBodyFalls;
        // A fall starts slowly (the knees give way, a death animation): not "settled" in its
        // first 1.2 s.
        const bool falling = b.fellAt != clock::time_point{} && now - b.fellAt < std::chrono::milliseconds(1200);
        const bool settled = !falling &&
                             (now - b.stillSince > std::chrono::milliseconds(600) || now - b.letGoAt > std::chrono::seconds(8));
        if (carrying || !settled) {
            out.moves.push_back(o);
            ++g_bodyMovesSent;
        } else {
            o.vel = {};
            out.rest.push_back(o);
            ++g_bodyRestsSent;
            b.ours = false;
            b.drivenAt = now;  // watched a little longer, then forgotten
            const bool fell = b.fellAt != clock::time_point{};
            if (fell ? g_fallLogs < 120 : g_bodyLogs < 60) {
                ++(fell ? g_fallLogs : g_bodyLogs);
                LOG_I(Sync, "objects: {} ({:08X}, the host's {:08X}) came to rest at ({:.0f}, {:.0f}, {:.0f}){}; told the others",
                      bodyName(actor), id, hostId, p.x, p.y, p.z,
                      fell ? std::format(" {:.1f} s after it died", std::chrono::duration<float>(now - b.fellAt).count())
                           : std::string());
            }
            b.fellAt = {};
        }
    }
    g_falling = std::any_of(g_bodies.begin(), g_bodies.end(), [](const auto& e) {
        return e.second.ours && e.second.fellAt != clock::time_point{};
    });
    // Host: where the bodies around the players lie, told once each has settled somewhere
    // new and every 6 s again (a guest that was loading, or came near later, hears it then).
    // Nick, Dec 21: "The raider body across the bridge still didn't sync up"; a body falls
    // its own way on every PC and only a carry was ever told.
    if (isHost && g_bodyOn && now - g_lieScanAt > std::chrono::seconds(1)) {
        g_lieScanAt = now;
        int told = 0;
        std::unordered_set<std::uint32_t> seen;
        for (const auto& r : nearbyBodies(60.f)) {
            auto* actor = deadActor(r.get());
            if (!actor || actor->IsDisabled() || !actor->Get3D()) continue;
            const auto id = actor->GetFormID();
            seen.insert(id);
            if (const auto b = g_bodies.find(id); b != g_bodies.end() &&
                                                  (b->second.ours || b->second.restCheck || b->second.restWaiting ||
                                                   now - b->second.drivenAt < std::chrono::seconds(3)))
                continue;  // being moved: its mover tells where it ends up
            RE::NiPoint3 p;
            if (!bodyPoint(actor, p)) continue;
            auto [it, fresh] = g_lying.try_emplace(id);
            auto& l = it->second;
            if (fresh || gapOf(p, l.last) > 8.f) l.stillSince = now;
            l.last = p;
            if (now - l.stillSince < std::chrono::milliseconds(1500)) continue;  // still falling or sliding
            const bool moved = !l.everTold || gapOf(p, l.told) > kLieSlack * 0.5f;
            if (!moved && now - l.toldAt < std::chrono::seconds(6)) continue;
            if (told >= 24) continue;  // the others in the next second
            ++told;
            ObjectState o;
            o.ref = id;
            o.base = kBodyBase;
            o.pos = {p.x, p.y, p.z};
            o.angle = {actor->data.angle.x, actor->data.angle.y, actor->data.angle.z};
            o.count = kBodyLies;
            out.rest.push_back(o);
            ++g_liesSent;
            if (moved && g_lieLogs < 80) {
                ++g_lieLogs;
                LOG_I(Sync, "objects: {} ({:08X}) lies at ({:.0f}, {:.0f}, {:.0f}){}; told the others", bodyName(actor), id, p.x,
                      p.y, p.z, l.everTold ? " (it moved)" : "");
            }
            l.told = p;
            l.toldAt = now;
            l.everTold = true;
        }
        std::erase_if(g_lying, [&seen](const auto& e) { return !seen.count(e.first); });
    }
    int announced = 0, baselined = 0;
    for (auto it = g_objects.begin(); it != g_objects.end();) {
        const auto id = it->first;
        auto& t = it->second;
        auto* ref = t.ref.get();
        if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
            // Gone from our world: picked up, or removed. The others hear it when it was an
            // item one of us dropped (ours they have a copy of, or our copy of theirs).
            if (ref && id < 0xFF000000u && g_pickups && now - t.firstSeen > std::chrono::seconds(3)) {
                // An item of the world itself was taken (or removed) here: gone for everyone.
                out.gone.push_back({we, id});
                ++g_pickupsSent;
                if (ref->IsDeleted() && g_tookFromWorld.size() < 4000) g_tookFromWorld.insert(id);
                LOG_I(Sync, "objects: {:08X} ({}) of the world is gone here ({}); telling the others", id, nameOf(t.base),
                      ref->IsDeleted() ? "taken" : "disabled");
            }
            if (ref && id >= 0xFF000000u) {
                if (t.copyOf != kNoPlayer) {
                    out.gone.push_back({t.copyOf, t.copyRef});
                    g_copyOf.erase(key(t.copyOf, t.copyRef));
                    LOG_I(Sync, "objects: our copy {:08X} of player {}'s {:08X} ({}) is gone here (picked up); telling them",
                          id, static_cast<int>(t.copyOf), t.copyRef, nameOf(t.base));
                } else if (t.reported) {
                    out.gone.push_back({we, id});
                    LOG_I(Sync, "objects: our {:08X} ({}) is gone (picked up); telling the others", id, nameOf(t.base));
                }
            }
            it = g_objects.erase(it);
            continue;
        }
        ++it;
        auto* node = ref->Get3D();
        if (!node) continue;  // its area isn't loaded right now
        const auto p = node->world.translate;
        const auto a = ref->data.angle;
        const float dt = std::chrono::duration<float>(now - t.readAt).count();
        const float moved = std::sqrt((p.x - t.pos.x) * (p.x - t.pos.x) + (p.y - t.pos.y) * (p.y - t.pos.y) +
                                      (p.z - t.pos.z) * (p.z - t.pos.z));
        const float turned = std::fabs(a.x - t.angle.x) + std::fabs(a.y - t.angle.y) + std::fabs(a.z - t.angle.z);
        const bool held = id == g_carried;
        const bool changed = moved > 0.5f || turned > 0.02f || held;
        if (moved > 0.5f && dt > 0.001f && dt < 0.5f) t.vel = {(p.x - t.pos.x) / dt, (p.y - t.pos.y) / dt, (p.z - t.pos.z) / dt};
        else if (moved <= 0.5f) t.vel = {};
        const auto before = t.pos, beforeAngle = t.angle;
        t.pos = p;
        t.angle = a;
        t.readAt = now;
        // Held for another player's reports, and none came for a while (they left, or their
        // "came to rest" is late): back to our own physics, so it can't hang in the air.
        if (t.held && !t.lost && now - t.drivenAt > std::chrono::milliseconds(1500)) {
            t.held = false;
            ++g_releases;
            scriptSetMotionType(ref, kMotionDynamic);
            ++g_calls;
            if (g_holdLogs < 40) {
                ++g_holdLogs;
                LOG_D(Sync, "objects: {:08X} ({}) got no more reports from player {} for 1.5 s; back to our own physics", id,
                      nameOf(t.base), static_cast<int>(t.drivenBy));
            }
        }
        if (t.lost) {
            t.moving = false;
            continue;
        }
        // Moved by someone else's reports: not ours to report.
        const bool driven = (t.drivenAt != clock::time_point{} && now - t.drivenAt < std::chrono::milliseconds(700)) ||
                            now < t.quietUntil;
        // The first three seconds everything settles after its area loads: not news.
        // (An item we just dropped ourselves is not waited for: the others should see it
        // fall.)
        if (driven || (now - t.firstSeen < std::chrono::seconds(3) && !t.ourDrop)) {
            t.moving = false;
            continue;
        }
        // An item created while playing (someone dropped it) that the others have not heard
        // of: they are told once where it lies, so they have it too. A few per look.
        const bool ownItem = id >= 0xFF000000u && t.copyOf == kNoPlayer;
        // Guest: an item of our own game from before the session (dropped junk) that the host's
        // game doesn't have is not part of the shared world: hidden until the session ends.
        // The host gets ten seconds first to say which of them it has too (the same save).
        if (ownItem && !isHost && g_hostWorld && !t.ourDrop && !t.hostHas) {
            if (now - g_sessionAt < std::chrono::seconds(10) || now - t.firstSeen < std::chrono::seconds(5)) continue;
            if (const auto c = g_copyOf.find(key(sessionHost(), id)); c != g_copyOf.end() && c->second == id) {
                t.hostHas = true;  // the same object in both games: nothing to hide, nothing to tell
                continue;
            }
            if (!g_place) continue;
            scriptEnable(ref, false);
            ++g_calls;
            g_hiddenOwn.push_back(id);
            if (g_hideLogs < 120) {
                ++g_hideLogs;
                LOG_I(Sync, "objects: {:08X} ({}) lay here in our own game before the session and isn't in the host's; hidden "
                            "until the session ends",
                      id, nameOf(t.base));
            }
            continue;
        }
        // Only the host tells of items that lay there before; a guest tells of what it drops.
        const bool mayTell = isHost || !g_hostWorld || t.ourDrop;
        if ((!t.reported || t.retell) && (ownItem || t.worldDrop) && mayTell && !changed && announced < 6) {
            ++announced;
            t.reported = true;
            t.retell = false;
            t.baseline = true;
            const auto told = stateOf(id, t);
            out.rest.push_back(told);
            if (t.ourDrop ? g_dropLogs < kDropLogs : g_moveLogs < 80) {
                ++(t.ourDrop ? g_dropLogs : g_moveLogs);
                if (t.ourDrop)
                    LOG_I(Sync, "objects: we dropped {:08X} ({}{}); telling the others where it lies ({:.0f}, {:.0f}, {:.0f})", id,
                          nameOf(t.base), told.count > 1 ? std::format(", {} of them", told.count) : "", told.pos.x, told.pos.y,
                          told.pos.z);
                else
                    LOG_D(Sync, "objects: {:08X} ({}) was created while playing (dropped); telling the others where it lies", id,
                          nameOf(t.base));
            }
            continue;
        }
        // Host: every loose object of the world around us is told once (and again when someone
        // joins): where it lies in the host's world is where it lies for everyone.
        if (isHost && g_hostWorld && !t.baseline && id < 0xFF000000u && !changed && !t.moving && baselined < 12) {
            ++baselined;
            ++g_baselineSent;
            t.baseline = true;
            out.rest.push_back(stateOf(id, t));
            continue;
        }
        // Guest: an object of the world the host hasn't spoken about yet is not ours to move
        // for everyone (it may lie somewhere else in the host's world).
        // What we pick up ourselves is the exception: carrying it is our doing, wherever the
        // host is, and the others must see it leave its place.
        if (held && !t.inHand) {
            t.inHand = true;
            if (!isHost && g_hostWorld && id < 0xFF000000u && !t.hostSaid && g_moveLogs < 80) {
                ++g_moveLogs;
                LOG_I(Sync, "objects: we picked up {:08X} ({}), which the host has not spoken about; reporting it all the same", id,
                      nameOf(t.base));
            }
        }
        if (!isHost && g_hostWorld && id < 0xFF000000u && !t.hostSaid && !t.inHand) {
            t.moving = false;
            continue;
        }
        if (changed) {
            if (!t.moving && g_moveLogs < 60) {
                ++g_moveLogs;
                LOG_D(Sync, "objects: {:08X} ({}) is moving in our game; reporting it. At ({:.0f}, {:.0f}, {:.0f}), angles "
                            "({:.2f}, {:.2f}, {:.2f}), its reference says ({:.0f}, {:.0f}, {:.0f})",
                      id, nameOf(t.base), p.x, p.y, p.z, a.x, a.y, a.z, ref->data.location.x, ref->data.location.y,
                      ref->data.location.z);
            }
            if (!t.moving) {
                t.startPos = before;
                t.startAngle = beforeAngle;
            }
            // Straight down, far, and not in our hands: there is no floor under it in our
            // game and it is falling out of the world (third Steam test: a guest's cigar
            // box fell 60 m again and again and dragged the host's down with it). Everyone
            // gets it back where it lay; here it is kept there.
            if (t.moving && !held && t.startPos.z - p.z > 700.f && std::fabs(p.x - t.startPos.x) < 70.f &&
                std::fabs(p.y - t.startPos.y) < 70.f) {
                t.moving = false;
                t.lost = true;
                ++g_lostCount;
                ObjectState back = stateOf(id, t);
                back.pos = {t.startPos.x, t.startPos.y, t.startPos.z};
                back.angle = {t.startAngle.x, t.startAngle.y, t.startAngle.z};
                back.vel = {};
                out.rest.push_back(back);
                if (g_place) {
                    scriptStopTranslation(ref);
                    scriptSetMotionType(ref, kMotionKeyframed);
                    scriptSetPosition(ref, t.startPos.x, t.startPos.y, t.startPos.z);
                    scriptSetAngle(ref, t.startAngle.x * kDegrees, t.startAngle.y * kDegrees, t.startAngle.z * kDegrees);
                    g_calls += 4;
                    t.held = true;
                }
                t.quietUntil = now + std::chrono::seconds(3);
                LOG_W(Sync, "objects: {:08X} ({}) fell {:.0f} m straight down in our game from ({:.0f}, {:.0f}, {:.0f}): no floor "
                            "under it here. Put back and kept in place; the others are told it lies where it lay (time {})",
                      id, nameOf(t.base), (t.startPos.z - p.z) / kUnitsPerMeter, t.startPos.x, t.startPos.y, t.startPos.z,
                      g_lostCount);
                continue;
            }
            t.moving = true;
            t.reported = true;
            t.movedAt = now;
            if (out.moves.size() < 2 * kMaxBatchObjects) out.moves.push_back(stateOf(id, t));
        } else if (t.moving && now - t.movedAt > std::chrono::milliseconds(400)) {
            t.moving = false;
            out.rest.push_back(stateOf(id, t));
            if (g_moveLogs < 80) {
                ++g_moveLogs;
                LOG_D(Sync, "objects: {:08X} ({}) came to rest at ({:.0f}, {:.0f}, {:.0f}), angles ({:.2f}, {:.2f}, {:.2f})", id,
                      nameOf(t.base), p.x, p.y, p.z, a.x, a.y, a.z);
            }
        }
    }
    g_movesSent += out.moves.size();
    g_restsSent += out.rest.size();
    g_goneSent += out.gone.size();

    if (now - g_summaryAt > std::chrono::seconds(10)) {
        g_summaryAt = now;
        int moving = 0, driven = 0;
        for (const auto& [id, t] : g_objects) {
            moving += t.moving;
            driven += t.drivenAt != clock::time_point{} && now - t.drivenAt < std::chrono::milliseconds(700);
        }
        auto line = std::format("objects: watching {} loose objects; {} moving in our game, {} moved by others' reports; sent "
                                "{} moves, {} rests, {} gone; got {} moves, {} rests; {} copies placed; {} script calls ({} "
                                "refused); host's world: {} told, {} already matched here, {} put right, {} waiting for "
                                "their area to load, {} of our own hidden; pickups: {} told, {} heard; taken out of our "
                                "physics for a mover {} times (given back {}); fell out of the world here {}; bodies carried: sent {} moves, {} rests, got {} moves, {} rests, {} calls{}; bodies "
                                "moved through their physics {} times ({} found no physics); where bodies lie: {} told, {} "
                                "heard, {} put right here; carried bodies steered {} frames, put outright {} times{}",
                                g_objects.size(), moving, driven, g_movesSent, g_restsSent, g_goneSent, g_movesGot, g_restsGot,
                                g_copiesPlaced, g_calls, g_refused, g_baselineSent, g_baselineSame, g_baselineMoved,
                                g_pendingRest.size(), g_hiddenOwn.size(), g_pickupsSent, g_pickupsGot, g_holds, g_releases,
                                g_lostCount, g_bodyMovesSent, g_bodyRestsSent, g_bodyMovesGot, g_bodyRestsGot, g_bodyCalls,
                                g_glideFails ? " (gliding doesn't move bodies here: put at each report)" : "", g_shifts,
                                g_shiftNone, g_liesSent, g_liesGot, g_liesMoved, g_followFrames, g_followPuts,
                                g_followFails.load() ? " (steering failed: put at each report)" : "");
        LOG_D(Sync, "{}", line);
        std::scoped_lock lock(g_debugMtx);
        g_debug = {std::move(line)};
    }
    return out;
}

namespace {

// Another player carries a body (or let go of one): ours of the same actor follows.
void applyBody(const ObjectState& o, bool rest, PlayerId we, clock::time_point now) {
    ++(rest ? g_bodyRestsGot : g_bodyMovesGot);
    if (!g_bodyOn) return;
    const auto id = npcs::ourIdOf(o.ref, we == sessionHost());
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* actor = deadActor(form ? form->As<RE::TESObjectREFR>() : nullptr);
    // Nobody else's word moves a body in our own hands.
    if (id && id == g_carried) return;
    // The host's word on where one of its bodies lies (told every few seconds, not only
    // after a carry): ours goes there, unless someone is moving it right now.
    if (o.count == kBodyLies) {
        ++g_liesGot;
        if (!actor || actor->IsDisabled() || !actor->Get3D() || !g_place) return;
        if (const auto b = g_bodies.find(id); b != g_bodies.end() &&
                                              (b->second.ours || b->second.restCheck || now - b->second.drivenAt < std::chrono::seconds(3)))
            return;
        RE::NiPoint3 own;
        if (!bodyPoint(actor, own)) return;
        const RE::NiPoint3 want{o.pos.x, o.pos.y, o.pos.z};
        const float gap = gapOf(want, own);
        if (gap <= kLieSlack) return;
        auto& b = g_bodies[id];
        if (!b.ref) b.ref = RE::NiPointer<RE::TESObjectREFR>(actor);
        b.drivenBy = o.owner;
        putBody(actor, b, want, now);
        b.drivenAt = now - std::chrono::seconds(12);  // forgotten soon after its check
        b.restCheck = true;
        b.restTries = 0;
        b.restAt = now + std::chrono::milliseconds(900);
        b.restPos = o.pos;
        ++g_liesMoved;
        if (g_lieLogs < 80) {
            ++g_lieLogs;
            LOG_I(Sync, "objects: {} ({:08X}, the host's {:08X}) lay {:.1f} m from where the host's lies; put there",
                  bodyName(actor), id, o.ref, gap / kUnitsPerMeter);
        }
        return;
    }
    // Ours of a body we have been moving and that is reloading its 3D right now: the word
    // is kept (a "put down") or skipped (a move), not dropped (Dec 20 test: the put-down came
    // while the guest's body had no 3D, was dropped, and the body never showed again).
    if (actor && !actor->Get3D() && g_bodies.count(id)) {
        auto& b = g_bodies[id];
        b.drivenAt = now;
        b.drivenBy = o.owner;
        if (rest) {
            b.restWaiting = true;
            b.restWaitUntil = now + std::chrono::seconds(8);
            b.restPos = o.pos;
            b.restCheck = false;
            if (g_bodyLogs < 60) {
                ++g_bodyLogs;
                LOG_I(Sync, "objects: player {} put down {} ({:08X}); ours has no 3D right now, put there when it has",
                      static_cast<int>(o.owner), bodyName(actor), id);
            }
        }
        return;
    }
    if (!actor || actor->IsDisabled() || !actor->Get3D()) {
        // A body that is still falling on its mover's PC is told many times a second; ours may
        // be a frame or two behind in dying. One line per body, not one per report.
        static std::unordered_set<std::uint32_t> said;
        if (said.size() > 5000) said.clear();
        if (g_bodyLogs < 60 && (rest || !g_bodies.count(id)) && said.insert(o.ref).second) {
            ++g_bodyLogs;
            LOG_I(Sync, "objects: player {} {} the body of the host's {:08X}; {}", static_cast<int>(o.owner),
                  rest ? "put down" : "carries", o.ref,
                  !id      ? "we have no actor for it"
                  : !form  ? "our game has nothing under that id"
                  : !actor ? "ours is not dead here"
                           : "ours is not loaded here");
        }
        return;
    }
    auto& b = g_bodies[id];
    if (!b.ref) b.ref = RE::NiPointer<RE::TESObjectREFR>(actor);
    // Both carry it: the host's word wins, then the lower player id.
    if (b.ours && id == g_carried && we < o.owner) return;
    if (b.ours && id != g_carried) b.ours = false;  // still settling from our throw: theirs now
    const bool first = now - b.drivenAt > std::chrono::seconds(2);
    b.drivenAt = now;
    b.drivenBy = o.owner;
    if (first && (o.count == kBodyFalls ? g_fallLogs < 120 : g_bodyLogs < 60)) {
        ++(o.count == kBodyFalls ? g_fallLogs : g_bodyLogs);
        LOG_I(Sync, "objects: player {} {} {} ({:08X}, the host's {:08X}); ours follows", static_cast<int>(o.owner),
              o.count == kBodyFalls ? (rest ? "says where it came to lie:" : "says how it falls dead:")
                                    : rest ? "put down" : "carries",
              bodyName(actor), id, o.ref);
    }
    if (!g_place) return;
    RE::NiPoint3 own;
    if (!bodyPoint(actor, own)) return;
    const auto loc = actor->GetPosition();
    const RE::NiPoint3 want{o.pos.x, o.pos.y, o.pos.z};
    const float gap = gapOf(want, own);
    b.restWaiting = false;
    if (rest) {
        followDone(b, now, o.count == kBodyFalls ? "it lies still on the host" : "put down");
        if (b.glided) scriptStopTranslation(actor);
        b.glided = false;
        b.checkAt = {};
        if (gap > 0.3f * kUnitsPerMeter) putBody(actor, b, want, now);
        b.restCheck = true;
        b.restTries = 0;
        b.restAt = now + std::chrono::milliseconds(900);
        b.restPos = o.pos;
        return;
    }
    b.restCheck = false;
    // Steered after its carrier every frame (onFrame); this is only where it is headed.
    if (followOn()) {
        if (b.aimAt == clock::time_point{}) {
            b.followSince = now;
            b.followFrames = b.followPuts = b.followSlowPuts = 0;
            b.followGapSum = b.followGapWorst = 0.f;
        }
        b.followsFall = o.count == kBodyFalls;
        b.aim = o.pos;
        b.aimVel = o.vel;
        b.aimAt = now;
        return;
    }
    b.aimAt = {};
    const int mode = g_bodyMove.load();
    const bool physics = shiftKnown();
    const bool place = physics || mode == 2 || (mode == 0 && g_glideFails);
    // Through its physics: at every report. Else put at its carrier's place at most three
    // times a second, and only once it has shown up again after the last put (each put
    // loads the body anew; ten a second left it with no 3D at all).
    if (now - b.calledAt < std::chrono::milliseconds(place && !physics ? 330 : 45)) return;
    if (place) {
        if (gap > (physics ? 0.1f : 0.75f) * kUnitsPerMeter) {
            b.calledAt = now;
            putBody(actor, b, want, now);
        }
        return;
    }
    b.calledAt = now;
    ++g_bodyCalls;
    // Glide where it will be a moment from now, at the speed it really has (as for items).
    constexpr float kLead = 0.2f;
    const RE::NiPoint3 aim{want.x + o.vel.x * kLead, want.y + o.vel.y * kLead, want.z + o.vel.z * kLead};
    const float dist = gapOf(aim, own);
    const float speed = std::clamp(dist / kLead, 20.f, 6000.f);
    const auto& a = actor->data.angle;
    scriptTranslateTo(actor, loc.x + aim.x - own.x, loc.y + aim.y - own.y, loc.z + aim.z - own.z, a.x * kDegrees,
                      a.y * kDegrees, a.z * kDegrees, speed);
    b.glided = true;
    // Does gliding move a body at all? Ours should have moved within 0.7 s when it is far.
    if (mode == 0 && !g_glideFails) {
        if (b.checkAt == clock::time_point{}) {
            b.checkAt = now + std::chrono::milliseconds(700);
            b.checkFrom = own;
        } else if (now >= b.checkAt) {
            if (gap > kUnitsPerMeter && gapOf(own, b.checkFrom) < 10.f) {
                g_glideFails = true;
                scriptStopTranslation(actor);
                LOG_W(Sync, "objects: gliding didn't move {} ({:08X}) in 0.7 s ({:.1f} m behind its carrier); bodies are put "
                            "at each report instead from now on (body_move = auto)",
                      bodyName(actor), id, gap / kUnitsPerMeter);
            }
            b.checkAt = {};
        }
    }
}

}  // namespace

// Host: one of its actors died just now. Where its body falls and comes to lie is told from
// this moment on, like a body someone threw: many times a second until it lies still, then
// once where it rests. Nick, Dec 21 night: "Where the enemies landed when they died was also
// not synced up". Until now the host only said where a body lay once it had been still for
// 1.5 s, which reached the guest 5 to 6 s after the death (both logs), and the guest's own
// body, fallen its own way, jumped there.
void bodyFell(std::uint32_t id) {
    if (!g_bodyOn || !g_weHost || !enabled()) return;
    auto* form = RE::TESForm::GetFormByID(id);
    auto* actor = deadActor(form ? form->As<RE::TESObjectREFR>() : nullptr);
    if (!actor || id == g_carried) return;
    const auto now = clock::now();
    auto& b = g_bodies[id];
    if (b.ours) return;
    b.ref = RE::NiPointer<RE::TESObjectREFR>(actor);
    b.ours = true;
    b.readAt = {};
    b.vel = {};
    b.letGoAt = now;
    b.stillSince = now;
    b.fellAt = now;
    g_falling = true;
    b.restCheck = false;
    b.aimAt = {};
    if (!bodyPoint(actor, b.last)) b.last = actor->GetPosition();
    ++g_fallsTold;
    if (g_fallLogs < 120) {
        ++g_fallLogs;
        LOG_I(Sync, "objects: {} ({:08X}) died at ({:.0f}, {:.0f}, {:.0f}); the others are told how it falls until it lies still",
              bodyName(actor), id, b.last.x, b.last.y, b.last.z);
    }
}

bool bodyInUse(std::uint32_t ours) {
    const auto it = g_bodies.find(ours);
    if (it == g_bodies.end()) return false;
    const auto& b = it->second;
    return b.ours || b.restCheck || clock::now() - b.drivenAt < std::chrono::seconds(10);
}

void onFrame() {
    if (g_bodies.empty()) return;
    const auto now = clock::now();
    const float dt = std::clamp(main_thread::frameDelta(), 1.f / 300.f, 0.1f);
    for (auto& [id, b] : g_bodies) {
        if (b.aimAt == clock::time_point{}) continue;
        // In our own hands now, or its carrier fell silent: our own physics has it again.
        if (b.ours || id == g_carried) {
            followDone(b, now, "ours now");
            continue;
        }
        if (now - b.aimAt > std::chrono::milliseconds(300)) {
            followDone(b, now, "its carrier fell silent");
            continue;
        }
        if (!followOn() || !g_place) {
            followDone(b, now, "steering is off");
            continue;
        }
        auto* actor = deadActor(b.ref.get());
        if (!actor || actor->IsDisabled() || !actor->Get3D()) continue;
        followBody(actor, b, now, dt);
    }
}

void apply(const std::vector<ObjectState>& objects, bool rest, PlayerId we) {
    if (!enabled()) return;
    const auto now = clock::now();
    (rest ? g_restsGot : g_movesGot) += objects.size();
    for (const auto& o : objects) {
        if (o.owner == we) continue;
        if (o.base == kBodyBase) {
            applyBody(o, rest, we, now);
            continue;
        }
        // An item of the world lying somewhere again (dropped back): not one to switch off.
        if (o.ref < 0xFF000000u && o.itemOf == kNoPlayer) g_goneLater.erase(o.ref);
        const auto id = resolve(o, now, we);
        // An item of the world that the sender took (and we switched off) and has dropped
        // again: ours comes back, and goes where they say once it has loaded.
        if (id && id < 0xFF000000u) {
            if (const auto s = g_switchedOff.find(id); s != g_switchedOff.end() && s->second == o.owner) {
                g_switchedOff.erase(s);
                auto* form = RE::TESForm::GetFormByID(id);
                auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
                if (ref && !ref->IsDeleted() && ref->IsDisabled()) {
                    g_objects.erase(id);
                    if (g_pendingRest.size() < 6000) {
                        auto at = o;
                        at.vel = {};
                        g_pendingRest[id] = at;
                    }
                    const bool sent = g_place && scriptEnable(ref, true);
                    ++g_calls;
                    if (g_worldDropLogs < 120) {
                        ++g_worldDropLogs;
                        LOG_I(Sync, "objects: player {} dropped {:08X} ({}), which they had taken from the world; ours is "
                                    "switched on again ({}) and goes to ({:.0f}, {:.0f}, {:.0f})",
                              static_cast<int>(o.owner), id, nameOf(o.base),
                              !g_place ? "not done: object_place = 0" : sent ? "call sent" : "call REFUSED", o.pos.x, o.pos.y,
                              o.pos.z);
                    }
                    continue;
                }
            }
            // Still coming back here (it has no 3D yet): its newest place is kept for then.
            if (const auto p = g_pendingRest.find(id); p != g_pendingRest.end() && !g_objects.count(id)) {
                auto* form = RE::TESForm::GetFormByID(id);
                auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
                if (ref && (ref->IsDisabled() || !ref->Get3D())) {
                    p->second = o;
                    p->second.vel = {};
                    continue;
                }
            }
        }
        if (!id) {
            // The host's word about an object of the world our game hasn't loaded: kept for
            // when it loads here.
            // (And a guest's word about one the host's game hasn't loaded: the same.)
            if (rest && o.ref < 0xFF000000u && g_hostWorld && g_pendingRest.size() < 6000 &&
                !RE::TESForm::GetFormByID(o.ref))
                g_pendingRest[o.ref] = o;
            continue;
        }
        if (!g_objects.count(id)) {
            auto* known = RE::TESForm::GetFormByID(id);
            auto* knownRef = known ? known->As<RE::TESObjectREFR>() : nullptr;
            if (rest && g_hostWorld && id < 0xFF000000u && (!knownRef || !knownRef->Get3D())) {
                if (g_pendingRest.size() < 6000) g_pendingRest[id] = o;
                continue;
            }
        }
        auto& t = g_objects[id];
        if (!t.ref) {
            auto* form = RE::TESForm::GetFormByID(id);
            t.ref = RE::NiPointer<RE::TESObjectREFR>(form ? form->As<RE::TESObjectREFR>() : nullptr);
            t.base = o.base;
            t.firstSeen = now;
        }
        auto* ref = t.ref.get();
        if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->Get3D()) continue;
        // Two PCs moving the same object: the host's word wins, then the lower player id.
        // Ours stands when we are moving it ourselves and outrank the sender.
        if (t.moving && we < o.owner) continue;
        if (o.owner == sessionHost()) t.hostSaid = true;
        // Already there (the usual case when the host tells where things lie): nothing to do.
        if (rest) {
            const auto here = ref->Get3D()->world.translate;
            const auto a = ref->data.angle;
            const float off = std::fabs(o.pos.x - here.x) + std::fabs(o.pos.y - here.y) + std::fabs(o.pos.z - here.z);
            const float turn = std::fabs(o.angle.x - a.x) + std::fabs(o.angle.y - a.y) + std::fabs(o.angle.z - a.z);
            const bool beingMoved = t.drivenAt != clock::time_point{} && now - t.drivenAt < std::chrono::seconds(2);
            if (!beingMoved && !t.moving && off < 3.f && turn < 0.06f) {
                ++g_baselineSame;
                continue;
            }
            if (!beingMoved) ++g_baselineMoved;
        }
        t.moving = false;
        t.lost = false;
        t.drivenAt = now;
        t.drivenBy = o.owner;
        if (g_applyLogs < 60) {
            ++g_applyLogs;
            LOG_D(Sync, "objects: player {} {} {:08X} ({}) {} ({:.0f}, {:.0f}, {:.0f}); ours ({:08X}) is at ({:.0f}, {:.0f}, "
                        "{:.0f}){}",
                  static_cast<int>(o.owner), rest ? "left" : "is moving", o.ref, nameOf(o.base), rest ? "at" : "through", o.pos.x,
                  o.pos.y, o.pos.z, id, t.pos.x, t.pos.y, t.pos.z, g_place ? "" : "; not moved (object_place = 0)");
        }
        if (!g_place) continue;
        bool sent = true;
        if (rest) {
            sent = scriptStopTranslation(ref);
            sent = scriptSetPosition(ref, o.pos.x, o.pos.y, o.pos.z) && sent;
            sent = scriptSetAngle(ref, o.angle.x * kDegrees, o.angle.y * kDegrees, o.angle.z * kDegrees) && sent;
            g_calls += 3;
            // It lies where its mover's game left it; from here our own physics has it again.
            if (t.held) {
                t.held = false;
                ++g_releases;
                sent = scriptSetMotionType(ref, kMotionDynamic) && sent;
                ++g_calls;
            }
        } else {
            // The game glides it. It used to be sent to where the object was when its report
            // left, at a speed that got it there in a tenth of a second: it arrived, stopped,
            // and jumped on at the next report (second Steam test: a carried object "glitching
            // across the screen"). Now it is sent to where the object will be a little later,
            // at the speed it really has, so one glide runs into the next. A few objects are
            // steered 16 times a second, many at once 10 times.
            int steered = 0;
            for (const auto& [otherId, other] : g_objects)
                steered += other.drivenAt != clock::time_point{} && now - other.drivenAt < std::chrono::milliseconds(700);
            if (now - t.calledAt < std::chrono::milliseconds(steered <= 2 ? 30 : steered <= 6 ? 58 : 95)) continue;
            // Out of our own physics for as long as its mover's reports come.
            if (g_hold && !t.held) {
                t.held = true;
                ++g_holds;
                const bool ok = scriptSetMotionType(ref, kMotionKeyframed);
                ++g_calls;
                if (g_holdLogs < 40) {
                    ++g_holdLogs;
                    LOG_D(Sync, "objects: {:08X} ({}) is moved by player {}: taken out of our own physics until it rests ({})", id,
                          nameOf(t.base), static_cast<int>(o.owner), ok ? "call sent" : "call REFUSED");
                }
            }
            constexpr float kLead = 0.2f;  // seconds ahead
            const Vec3 aim{o.pos.x + o.vel.x * kLead, o.pos.y + o.vel.y * kLead, o.pos.z + o.vel.z * kLead};
            const auto here = ref->Get3D()->world.translate;
            const float dist = std::sqrt((aim.x - here.x) * (aim.x - here.x) + (aim.y - here.y) * (aim.y - here.y) +
                                         (aim.z - here.z) * (aim.z - here.z));
            const float speed = std::clamp(dist / kLead, 20.f, 6000.f);
            sent = scriptTranslateTo(ref, aim.x, aim.y, aim.z, o.angle.x * kDegrees, o.angle.y * kDegrees,
                                     o.angle.z * kDegrees, speed);
            ++g_calls;
        }
        t.calledAt = now;
        // It settles after being put down (longer on a guest, whose word counts for less).
        t.quietUntil = now + (rest ? std::chrono::milliseconds(we == sessionHost() ? 1200 : 3000) : std::chrono::milliseconds(1000));
        if (!sent) ++g_refused;
    }
}

namespace {
// An item of the world another player took: switched off here (it is that player's now).
void switchOffTaken(RE::TESObjectREFR* ref, PlayerId owner, bool late) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (!ref || ref->IsDeleted() || ref->IsDisabled() || !looseKind(base)) return;
    const auto id = ref->GetFormID();
    if (g_place) scriptEnable(ref, false);
    if (g_switchedOff.size() < 4000) g_switchedOff[id] = owner;
    LOG_I(Sync, "objects: player {} took {:08X} ({}) from the world{}; {} here", static_cast<int>(owner), id,
          nameOf(base->GetFormID()), late ? " while it wasn't loaded here" : "",
          g_place ? "switched off" : "left alone (object_place = 0)");
}
}  // namespace

void gone(const ObjectGone& g, PlayerId we) {
    if (!enabled()) return;
    if (g.owner == we) {
        // Someone picked up their copy of an item we dropped: ours goes too.
        if (g.ref < 0xFF000000u) return;  // items of the world itself: shared loot is a later step
        if (const auto it = g_objects.find(g.ref); it != g_objects.end()) g_objects.erase(it);
        if (g_place) removeObject(g.ref, "another player picked up their copy of it");
        return;
    }
    if (g.ref < 0xFF000000u) {
        // An item of the world itself that another player took: gone here too (not deleted,
        // only switched off: it is that player's now).
        if (!g_pickups) return;
        ++g_pickupsGot;
        g_pendingRest.erase(g.ref);
        g_objects.erase(g.ref);
        g_copyOf.erase(key(g.owner, g.ref));
        auto* form = RE::TESForm::GetFormByID(g.ref);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (!ref || !ref->Get3D()) {
            // Its place isn't loaded here (we are elsewhere, or on a loading screen): done
            // when it loads. Before, this was dropped, and the item was still there for us
            // once we got there.
            if (g_goneLater.size() < 4000 && !g_goneLater.count(g.ref)) {
                g_goneLater[g.ref] = g.owner;
                if (g_worldDropLogs < 120) {
                    ++g_worldDropLogs;
                    LOG_I(Sync, "objects: player {} took {:08X} from the world; not loaded here, switched off when it loads",
                          static_cast<int>(g.owner), g.ref);
                }
            }
            return;
        }
        switchOffTaken(ref, g.owner, false);
        return;
    }
    const auto k = key(g.owner, g.ref);
    g_later.erase(k);
    const auto it = g_copyOf.find(k);
    if (it == g_copyOf.end()) return;
    const auto ours = it->second;
    g_copyOf.erase(it);
    if (!ours || ours < 0xFF000000u) return;
    g_objects.erase(ours);
    if (g_place) removeObject(ours, std::format("player {}'s item {:08X} is gone from their game", static_cast<int>(g.owner), g.ref).c_str());
}

void clear() {
    if (!g_objects.empty()) LOG_I(Sync, "objects: session over; {} objects no longer watched", g_objects.size());
    // Nothing stays out of the game's physics after the session.
    int freed = 0;
    for (auto& [id, t] : g_objects)
        if (t.held && t.ref && !t.ref->IsDeleted()) freed += scriptSetMotionType(t.ref.get(), kMotionDynamic);
    if (freed) LOG_I(Sync, "objects: {} objects given back to the game's physics", freed);
    // A guest's own items from before the session come back with its own world.
    int shown = 0;
    for (const auto id : g_hiddenOwn) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (ref && !ref->IsDeleted() && ref->IsDisabled()) shown += scriptEnable(ref, true);
    }
    if (!g_hiddenOwn.empty())
        LOG_I(Sync, "objects: {} of the {} items of our own game hidden for the session are shown again", shown,
              g_hiddenOwn.size());
    g_hiddenOwn.clear();
    g_pendingRest.clear();
    g_tookFromWorld.clear();
    g_switchedOff.clear();
    g_goneLater.clear();
    g_worldDropLogs = 0;
    for (auto& [id, b] : g_bodies)
        if (b.glided && b.ref && !b.ref->IsDeleted()) scriptStopTranslation(b.ref.get());
    g_bodies.clear();
    g_lying.clear();
    g_glideFails = true;
    g_sessionAt = {};
    g_lastCell = nullptr;
    g_objects.clear();
    g_copyOf.clear();
    g_copyTries.clear();
    g_wanted.clear();
    g_later.clear();
    g_unknownLogged.clear();
    g_scanAt = {};
    g_carried = 0;
    g_carrying = false;
    g_falling = false;
    std::scoped_lock lock(g_debugMtx);
    g_debug.clear();
}

namespace {
// The loaded references of the world (ids from the game's files, enabled, with 3D) within
// `meters` of our own character (and of other players' stand-ins with `aroundOthers`)
// that `want` picks, at most `limit` of them.
// `madeToo`: also references the game created while playing (FF ids).
template <class Want>
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyRefs(float meters, bool aroundOthers, std::size_t limit, Want want,
                                                         bool madeToo = false) {
    std::vector<RE::NiPointer<RE::TESObjectREFR>> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_cellProblem || !player || !player->parentCell) return out;
    const float range = meters * kUnitsPerMeter;
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    const auto addCell = [&](RE::TESObjectCELL* c) {
        if (c && std::find(cells.begin(), cells.end(), c) == cells.end() && cells.size() < 12) cells.push_back(c);
    };
    if (aroundOthers)
        for (const auto id : anim_drive::liveActors(3000)) {
            auto* form = RE::TESForm::GetFormByID(id);
            if (auto* actor = form ? form->As<RE::Actor>() : nullptr) addCell(actor->parentCell);
        }
    std::vector<RE::NiPoint3> centres{player->GetPosition()};
    if (aroundOthers)
        for (const auto& s : Puppets::get().standIns()) {
            addCell(s.actor->parentCell);
            centres.push_back(s.actor->GetPosition());
        }
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) continue;
        if (cell->references.size() > 200000) {  // not a list: see scan()
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || (!madeToo && ref->GetFormID() >= 0xFF000000u) || ref->IsDeleted() || ref->IsDisabled() ||
                !ref->Get3D())
                continue;
            auto* base = ref->GetObjectReference();
            if (!base || !want(ref, base)) continue;
            const auto p = ref->GetPosition();
            for (const auto& c : centres) {
                const float d = std::sqrt((p.x - c.x) * (p.x - c.x) + (p.y - c.y) * (p.y - c.y) + (p.z - c.z) * (p.z - c.z));
                if (d <= range) {
                    if (out.size() < limit) out.push_back(r);
                    break;
                }
            }
        }
        cell->spinLock.unlock();
    }
    return out;
}
}  // namespace

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyContainers(float meters) {
    return nearbyRefs(meters, true, 400,
                      [](RE::TESObjectREFR*, RE::TESBoundObject* base) { return base->Is(RE::ENUM_FORM_ID::kCONT); });
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyBodies(float meters) {
    std::vector<RE::Actor*> standIns;
    for (const auto& s : Puppets::get().standIns()) standIns.push_back(s.actor);
    return nearbyRefs(
        meters, true, 200,
        [&standIns](RE::TESObjectREFR* ref, RE::TESBoundObject*) {
            auto* actor = ref->As<RE::Actor>();
            return actor && actor->lifeState == 2 && actor != RE::PlayerCharacter::GetSingleton() &&
                   std::find(standIns.begin(), standIns.end(), actor) == standIns.end();
        },
        true);
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyLiving(float meters) {
    std::vector<RE::Actor*> standIns;
    for (const auto& s : Puppets::get().standIns()) standIns.push_back(s.actor);
    return nearbyRefs(
        meters, true, 400,
        [&standIns](RE::TESObjectREFR* ref, RE::TESBoundObject*) {
            auto* actor = ref->As<RE::Actor>();
            return actor && actor->lifeState == 0 && actor != RE::PlayerCharacter::GetSingleton() &&
                   std::find(standIns.begin(), standIns.end(), actor) == standIns.end();
        },
        true);
}
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyActors(float meters) {
    std::vector<RE::Actor*> standIns;
    for (const auto& s : Puppets::get().standIns()) standIns.push_back(s.actor);
    return nearbyRefs(
        meters, false, 300,
        [&standIns](RE::TESObjectREFR* ref, RE::TESBoundObject*) {
            auto* actor = ref->As<RE::Actor>();
            return actor && actor != RE::PlayerCharacter::GetSingleton() && !anim_drive::standInBaseOf(actor) &&
                   std::find(standIns.begin(), standIns.end(), actor) == standIns.end();
        },
        true);
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyMadeOf(std::uint32_t baseForm, float meters) {
    return nearbyRefs(
        meters, false, 64,
        [baseForm](RE::TESObjectREFR* ref, RE::TESBoundObject* base) {
            return ref->GetFormID() >= 0xFF000000u && base->GetFormID() == baseForm;
        },
        true);
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyLocks(float meters) {
    return nearbyRefs(meters, false, 600, [](RE::TESObjectREFR* ref, RE::TESBoundObject*) {
        return !ref->As<RE::Actor>() && ref->extraList && ref->extraList->HasType(RE::EXTRA_DATA_TYPE::kLock);
    });
}

namespace {
bool pickupKind(const RE::TESForm* base) {
    using F = RE::ENUM_FORM_ID;
    return base && base->Is(F::kMISC, F::kWEAP, F::kARMO, F::kAMMO, F::kALCH, F::kBOOK, F::kNOTE, F::kKEYM);
}
}  // namespace

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyDoors(float meters) {
    return nearbyRefs(meters, false, 600, [](RE::TESObjectREFR* ref, RE::TESBoundObject* base) {
        return !ref->As<RE::Actor>() && (base->Is(RE::ENUM_FORM_ID::kDOOR) || base->Is(RE::ENUM_FORM_ID::kCONT));
    });
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyWorldItems(float meters) {
    return nearbyRefs(meters, false, 2000, [](RE::TESObjectREFR* ref, RE::TESBoundObject* base) {
        return !ref->As<RE::Actor>() && pickupKind(base);
    });
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyActorsToCheck(float meters) {
    std::vector<RE::Actor*> standIns;
    for (const auto& s : Puppets::get().standIns()) standIns.push_back(s.actor);
    return nearbyRefs(meters, false, 400, [&standIns](RE::TESObjectREFR* ref, RE::TESBoundObject*) {
        auto* actor = ref->As<RE::Actor>();
        return actor && actor != RE::PlayerCharacter::GetSingleton() &&
               std::find(standIns.begin(), standIns.end(), actor) == standIns.end();
    });
}

int itemHere(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->As<RE::Actor>() || !pickupKind(ref->GetObjectReference())) return -1;
    if (ref->IsDeleted() || ref->IsDisabled()) return 0;
    return ref->parentCell && ref->Get3D() ? 1 : -1;
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyHazards(float meters) {
    // Not through nearbyRefs: a hazard is made while the game runs (an FF id) and need not
    // have a model of its own (its fire is an effect).
    std::vector<RE::NiPointer<RE::TESObjectREFR>> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_cellProblem || !player || !player->parentCell) return out;
    const float range = meters * kUnitsPerMeter;
    const auto  here = player->GetPosition();
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    for (const auto& s : Puppets::get().standIns())
        if (s.actor->parentCell && std::find(cells.begin(), cells.end(), s.actor->parentCell) == cells.end() && cells.size() < 6)
            cells.push_back(s.actor->parentCell);
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) continue;
        if (cell->references.size() > 200000) {  // not a list: see scan()
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || !ref->Is(RE::ENUM_FORM_ID::kPHZD) || ref->IsDeleted() || ref->IsDisabled()) continue;
            const auto p = ref->GetPosition();
            const float d = std::sqrt((p.x - here.x) * (p.x - here.x) + (p.y - here.y) * (p.y - here.y) +
                                      (p.z - here.z) * (p.z - here.z));
            if (d <= range && out.size() < 200) out.push_back(r);
        }
        cell->spinLock.unlock();
    }
    return out;
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyBreakables(float meters) {
    return nearbyRefs(meters, false, 600, [](RE::TESObjectREFR* ref, RE::TESBoundObject* base) {
        // Characters break in their own way (limbs, death), synced elsewhere.
        if (base->Is(RE::ENUM_FORM_ID::kNPC_) || base->Is(RE::ENUM_FORM_ID::kLVLN) || ref->As<RE::Actor>()) return false;
        const auto* destructible = base->As<RE::BGSDestructibleObjectForm>();
        return destructible && destructible->data && destructible->data->numStages > 0 && destructible->data->stagesArray;
    });
}

std::vector<Watched> nearbyWatched(float meters, unsigned what) {
    std::vector<Watched> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_cellProblem || !player || !player->parentCell || !what) return out;
    const float range = meters * kUnitsPerMeter;
    const auto here = player->GetPosition();
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    const auto addCell = [&](RE::TESObjectCELL* c) {
        if (c && std::find(cells.begin(), cells.end(), c) == cells.end() && cells.size() < 12) cells.push_back(c);
    };
    std::vector<RE::Actor*> standIns;
    for (const auto& s : Puppets::get().standIns()) {
        standIns.push_back(s.actor);
        addCell(s.actor->parentCell);
    }
    for (const auto id : anim_drive::liveActors(3000)) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (auto* actor = form ? form->As<RE::Actor>() : nullptr) addCell(actor->parentCell);
    }
    using F = RE::ENUM_FORM_ID;
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) continue;
        if (cell->references.size() > 200000) {  // not a list: see scan()
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || ref->IsDeleted()) continue;
            const bool made = ref->GetFormID() >= 0xFF000000u;
            const bool disabled = ref->IsDisabled();
            unsigned   is = 0;
            if (auto* actor = ref->As<RE::Actor>()) {
                if ((what & kWatchActors) && !disabled && actor != player && actor->Get3D() &&
                    std::find(standIns.begin(), standIns.end(), actor) == standIns.end())
                    is = kWatchActors;
            } else if (!made && (ref->Is(F::kPGRE) || ref->Is(F::kPMIS))) {
                if ((what & kWatchMines) && !disabled && ref->Get3D()) is = kWatchMines;
            } else if (!made && (what & kWatchFixtures)) {
                auto* base = ref->GetObjectReference();
                if (base && (base->Is(F::kACTI) || base->Is(F::kSTAT) || base->Is(F::kMSTT) || base->Is(F::kLIGH) ||
                             base->Is(F::kDOOR) || base->Is(F::kTERM)))
                    is = kWatchFixtures;
            }
            if (!is) continue;
            const auto p = ref->GetPosition();
            const float d = std::sqrt((p.x - here.x) * (p.x - here.x) + (p.y - here.y) * (p.y - here.y) +
                                      (p.z - here.z) * (p.z - here.z));
            if (d <= range && out.size() < 30000) out.push_back({r, is, disabled});
        }
        cell->spinLock.unlock();
    }
    return out;
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyMade(float meters) {
    return nearbyRefs(
        meters, true, 6000,
        [](RE::TESObjectREFR* ref, RE::TESBoundObject* base) {
            return ref->GetFormID() >= 0xFF000000u && base->GetFormID() < 0xFF000000u && !ref->As<RE::Actor>() &&
                   !base->Is(RE::ENUM_FORM_ID::kNPC_) && !base->Is(RE::ENUM_FORM_ID::kLVLN);
        },
        true);
}

std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyDeleted(float meters) {
    std::vector<RE::NiPointer<RE::TESObjectREFR>> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_cellProblem || !player || !player->parentCell) return out;
    const float range = meters * kUnitsPerMeter;
    const auto here = player->GetPosition();
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    for (const auto id : anim_drive::liveActors(3000)) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        if (actor && actor->parentCell && std::find(cells.begin(), cells.end(), actor->parentCell) == cells.end() &&
            cells.size() < 12)
            cells.push_back(actor->parentCell);
    }
    using F = RE::ENUM_FORM_ID;
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) continue;
        if (cell->references.size() > 200000) {  // not a list: see scan()
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || ref->GetFormID() >= 0xFF000000u || !ref->IsDeleted()) continue;
            auto* base = ref->GetObjectReference();
            if (!base || !(base->Is(F::kSTAT) || base->Is(F::kSCOL) || base->Is(F::kMSTT) || base->Is(F::kFURN) ||
                           base->Is(F::kACTI) || base->Is(F::kTREE) || base->Is(F::kFLOR) || base->Is(F::kLIGH) ||
                           base->Is(F::kDOOR) || base->Is(F::kCONT)))
                continue;
            const auto p = ref->GetPosition();
            const float d = std::sqrt((p.x - here.x) * (p.x - here.x) + (p.y - here.y) * (p.y - here.y) +
                                      (p.z - here.z) * (p.z - here.z));
            if (d <= range && out.size() < 4000) out.push_back(r);
        }
        cell->spinLock.unlock();
    }
    return out;
}

RE::NiPointer<RE::TESObjectREFR> nearestOf(std::uint32_t baseForm, const RE::NiPoint3& at, float meters) {
    RE::NiPointer<RE::TESObjectREFR> best;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_cellProblem || !player || !player->parentCell || !baseForm) return best;
    float bestD = meters * kUnitsPerMeter;
    std::vector<RE::TESObjectCELL*> cells{player->parentCell};
    for (const auto& s : Puppets::get().standIns())
        if (s.actor->parentCell && std::find(cells.begin(), cells.end(), s.actor->parentCell) == cells.end())
            cells.push_back(s.actor->parentCell);
    for (auto* cell : cells) {
        if (!tryLock(cell->spinLock)) continue;
        if (cell->references.size() > 200000) {  // not a list: see scan()
            cell->spinLock.unlock();
            break;
        }
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->Get3D()) continue;
            auto* base = ref->GetObjectReference();
            if (!base || base->GetFormID() != baseForm) continue;
            const auto p = ref->GetPosition();
            const float d = std::sqrt((p.x - at.x) * (p.x - at.x) + (p.y - at.y) * (p.y - at.y) + (p.z - at.z) * (p.z - at.z));
            if (d <= bestD) {
                bestD = d;
                best = r;
            }
        }
        cell->spinLock.unlock();
    }
    return best;
}

void playerJoined(const char* why) {
    int n = 0;
    for (auto& [id, t] : g_objects) {
        t.baseline = false;
        if (id >= 0xFF000000u && t.copyOf == kNoPlayer && t.reported) t.retell = true;
        ++n;
    }
    LOG_I(Sync, "objects: {}; the {} loose objects around us are told again", why, n);
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::objects
