#include "workshop.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <numbers>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "containers.h"
#include "crafting.h"
#include "crash_log.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"
#include "settlements.h"

namespace wp::plugin::workshop {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr float         kUnitsPerMeter = 70.f;
constexpr float         kDegrees = 180.f / std::numbers::pi_v<float>;
constexpr float         kRangeMeters = 120.f;
constexpr float         kPlaceMeters = 150.f;        // a copy is placed when we are this near
constexpr float         kSameSpot = 12.f;            // units: closer than this is the same place
constexpr float         kSameTurn = 0.02f;           // radians
constexpr std::uint32_t kWorkshopItemKeyword = 0x00054BA6u;  // WorkshopItemKeyword (Fallout4.esm)
constexpr std::uint32_t kMade = 0xFF000000u;         // ids from here up were made while playing
constexpr int           kLogBudget = 400;

std::atomic<bool> g_on{true}, g_hostWorld{true}, g_materials{true};
std::atomic<bool> g_active{false}, g_installed{false}, g_ready{false}, g_weHost{false};
std::atomic<int>  g_we{kNoPlayer};

// What the game announced (any thread, in practice the game's own).
struct Event {
    BuildChange   what = BuildChange::Placed;
    std::uint32_t id = 0, base = 0, workshop = 0;
    RE::NiPoint3  pos, angle;
    std::uint16_t scale = 100;
    clock::time_point at{};
};
std::mutex                  g_mtx;     // g_events, g_out
std::vector<Event>          g_events;
std::vector<WorkshopChange> g_out;
std::atomic<std::uint64_t>  g_placedEvents{0}, g_movedEvents{0}, g_destroyedEvents{0};

// Game thread only from here on.
bool            g_canLink = false, g_canSetLink = false, g_canScale = false, g_canFindBench = false, g_canArea = false;
bool            g_canPlacing = false;
RE::BGSKeyword* g_keyword = nullptr;

// An object the party shares: one we told the others about, or our copy of one of theirs.
struct Known {
    PlayerId          maker = kNoPlayer;   // whose id `theirs` is
    std::uint32_t     theirs = 0;
    std::uint32_t     base = 0, workshop = 0;
    RE::NiPoint3      pos, angle;
    std::uint16_t     scale = 100;
    bool              copy = false;        // we placed it for someone else's
    clock::time_point quietUntil{};        // we just put it somewhere: what it does now is not news
};
std::unordered_map<std::uint32_t, Known>         g_known;    // by our id
std::unordered_map<std::uint64_t, std::uint32_t> g_localOf;  // (maker, their id) -> our id
// Guest: what our own save had built, which the host's game has not spoken of.
struct Own {
    std::uint32_t base = 0, workshop = 0;
    RE::NiPoint3  pos;
    bool          hidden = false;
};
std::unordered_map<std::uint32_t, Own>              g_own;
std::unordered_set<std::uint32_t>                   g_scrapped;   // objects of the world known to be gone (told or heard)
// Guest: objects of the world our own save had scrapped before the session. Never told, and
// kept apart from g_scrapped: an object we scrap now must not be taken for one of these.
std::unordered_set<std::uint32_t>                   g_goneBefore;
std::unordered_set<std::uint32_t>                   g_told;       // settlements (workbench ids) told in full
std::unordered_set<std::uint32_t>                   g_scannedBench;  // guest: workbenches whose built objects we have looked at
std::unordered_map<std::uint64_t, WorkshopChange>   g_pending;    // to place or move once it can be done here
std::unordered_map<std::uint64_t, int>              g_placeTries;
std::unordered_set<std::uint32_t>                   g_goneLater;  // objects of the world to switch off once loaded here
struct Refresh {
    std::uint32_t     id = 0;
    int               step = 0;
    clock::time_point at{};
};
std::vector<Refresh> g_refresh;  // moved objects: switched off and on a moment later, so their collision follows

clock::time_point g_scanAt{}, g_pendingAt{}, g_summaryAt{}, g_matAt{}, g_matQuietUntil{};
bool              g_menuOpen = false;
int               g_scans = 0, g_deletedScans = 0, g_pendingRuns = 0;
std::uint32_t     g_lastBench = 0;
// Materials: what the workbench held at the last look.
std::uint32_t                         g_matBench = 0;
std::map<std::uint32_t, std::int32_t> g_matHeld;
std::uint64_t                         g_matActivity = 0;

std::uint64_t g_sentPlaced = 0, g_sentMoved = 0, g_sentRemoved = 0, g_baselineTold = 0, g_baselineGone = 0;
std::uint64_t g_gotPlaced = 0, g_gotMoved = 0, g_gotRemoved = 0, g_copies = 0, g_adopted = 0, g_hiddenCount = 0;
std::uint64_t g_materialsTold = 0, g_fallbacks = 0, g_lookedFirst = 0;
int           g_logs = 0;

std::uint64_t keyOf(PlayerId maker, std::uint32_t ref) { return (static_cast<std::uint64_t>(maker) << 32) | ref; }

bool logNow() {
    if (g_logs >= kLogBudget) return false;
    ++g_logs;
    return true;
}

template <class Id>
bool known(const Id& id) {
    return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
}

std::string nameOf(std::uint32_t base) {
    auto* form = RE::TESForm::GetFormByID(base);
    if (!form) return std::format("{:08X}", base);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", base) : std::format("{:08X} '{}'", base, name);
}

// The reference under an id of ours, unless the game holds it as deleted.
RE::TESObjectREFR* refOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? ref : nullptr;
}

bool loaded(RE::TESObjectREFR* ref) { return ref && !ref->IsDisabled() && ref->parentCell && ref->Get3D(); }

std::uint16_t scaleOf(RE::TESObjectREFR* ref) {
    const auto s = ref->refScale;
    return s >= 1 && s <= 2000 ? s : std::uint16_t{100};
}

// The workbench a built object belongs to (the game ties each to it), 0 when none.
std::uint32_t workshopOf(RE::TESObjectREFR* ref) {
    if (!g_canLink || !g_keyword || !ref) return 0;
    auto* bench = ref->GetLinkedRef(g_keyword);
    return bench ? bench->GetFormID() : 0;
}

// The workbench of the settlement our character stands in, 0 when in none.
std::uint32_t benchHere(RE::PlayerCharacter* player) {
    if (!g_canFindBench || !player || !player->parentCell) return 0;
    auto* bench = RE::Workshop::FindNearestValidWorkshop(*player);
    return bench ? bench->GetFormID() : 0;
}

// The object our own character holds in workshop mode right now (the green outline of
// what is being built or moved), 0 when none: not something that stands anywhere yet.
std::uint32_t beingPlaced() {
    if (!g_canPlacing) return 0;
    RE::ObjectRefHandle held;
    if (!rtti::copyBytes(RE::Workshop::GetPlacementItem(), &held, sizeof(held)) || !held) return 0;
    const auto ref = held.get();
    return ref ? ref->GetFormID() : 0;
}

float gap(const RE::NiPoint3& a, const RE::NiPoint3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}
float gap(const RE::NiPoint3& a, const Vec3& b) { return gap(a, RE::NiPoint3{b.x, b.y, b.z}); }

// The smallest turn between two angles.
float turn(float a, float b) {
    float d = std::fmod(std::fabs(a - b), 2.f * std::numbers::pi_v<float>);
    return d > std::numbers::pi_v<float> ? 2.f * std::numbers::pi_v<float> - d : d;
}
bool sameTurn(const RE::NiPoint3& a, const RE::NiPoint3& b) {
    return turn(a.x, b.x) < kSameTurn && turn(a.y, b.y) < kSameTurn && turn(a.z, b.z) < kSameTurn;
}

Event eventOf(BuildChange what, RE::TESObjectREFR* ref, std::uint32_t workshop) {
    Event e;
    e.what = what;
    e.id = ref->GetFormID();
    auto* base = ref->GetObjectReference();
    e.base = base ? base->GetFormID() : 0;
    e.workshop = workshop;
    e.pos = ref->GetPosition();
    e.angle = RE::NiPoint3{ref->data.angle.x, ref->data.angle.y, ref->data.angle.z};
    e.scale = scaleOf(ref);
    return e;
}

void note(BuildChange what, const RE::NiPointer<RE::TESObjectREFR>& item, const RE::NiPointer<RE::TESObjectREFR>& bench,
          std::atomic<std::uint64_t>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
    if (!g_on.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed)) return;
    auto* ref = item.get();
    if (!ref) return;
    auto e = eventOf(what, ref, bench ? bench->GetFormID() : 0);
    e.at = clock::now();
    std::scoped_lock lock(g_mtx);
    if (g_events.size() < 2000) g_events.push_back(e);
}

class PlacedSink final : public RE::BSTEventSink<RE::Workshop::ItemPlacedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::Workshop::ItemPlacedEvent& e,
                                          RE::BSTEventSource<RE::Workshop::ItemPlacedEvent>*) override {
        note(BuildChange::Placed, e.placedItem, e.workshop, g_placedEvents);
        return RE::BSEventNotifyControl::kContinue;
    }
};
class MovedSink final : public RE::BSTEventSink<RE::Workshop::ItemMovedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::Workshop::ItemMovedEvent& e,
                                          RE::BSTEventSource<RE::Workshop::ItemMovedEvent>*) override {
        note(BuildChange::Moved, e.movedItem, e.workshop, g_movedEvents);
        return RE::BSEventNotifyControl::kContinue;
    }
};
class DestroyedSink final : public RE::BSTEventSink<RE::Workshop::ItemDestroyedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::Workshop::ItemDestroyedEvent& e,
                                          RE::BSTEventSource<RE::Workshop::ItemDestroyedEvent>*) override {
        note(BuildChange::Removed, e.objectDestroyed, e.workshop, g_destroyedEvents);
        return RE::BSEventNotifyControl::kContinue;
    }
};
PlacedSink    g_placedSink;
MovedSink     g_movedSink;
DestroyedSink g_destroyedSink;

void queue(const WorkshopChange& c) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 6000) g_out.push_back(c);
}

WorkshopChange changeOf(BuildChange what, PlayerId maker, std::uint32_t theirs, const Event& e) {
    WorkshopChange c;
    c.what = what;
    c.maker = maker;
    c.ref = theirs;
    c.base = e.base;
    c.pos = {e.pos.x, e.pos.y, e.pos.z};
    c.angle = {e.angle.x, e.angle.y, e.angle.z};
    c.scale = e.scale;
    c.workshop = e.workshop < kMade ? e.workshop : 0;
    return c;
}

void forget(std::uint32_t ours) {
    if (const auto it = g_known.find(ours); it != g_known.end()) {
        g_localOf.erase(keyOf(it->second.maker, it->second.theirs));
        g_known.erase(it);
    }
}

Known& remember(std::uint32_t ours, PlayerId maker, std::uint32_t theirs, const Event& e, bool copy) {
    forget(ours);
    auto& k = g_known[ours];
    k.maker = maker;
    k.theirs = theirs;
    k.base = e.base;
    k.workshop = e.workshop;
    k.pos = e.pos;
    k.angle = e.angle;
    k.scale = e.scale;
    k.copy = copy;
    g_localOf[keyOf(maker, theirs)] = ours;
    g_own.erase(ours);
    return k;
}

// Something our own game did in workshop mode. `how`: how we noticed.
void ownChange(const Event& e, const char* how) {
    const auto we = static_cast<PlayerId>(g_we.load());
    if (we == kNoPlayer || !e.id) return;
    if (e.workshop && e.workshop < kMade) g_lastBench = e.workshop;
    auto what = e.what;
    const auto it = g_known.find(e.id);
    // An id of the world, or one the others know already, that is "placed": it was moved.
    if (what == BuildChange::Placed && (e.id < kMade || it != g_known.end())) what = BuildChange::Moved;
    switch (what) {
        case BuildChange::Placed: {
            if (!e.base || e.base >= kMade) return;
            remember(e.id, we, e.id, e, false);
            queue(changeOf(BuildChange::Placed, we, e.id, e));
            ++g_sentPlaced;
            if (logNow())
                LOG_I(Sync, "workshop: we built {:08X} ({}) at ({:.0f}, {:.0f}, {:.0f}), workbench {:08X} ({}); the others are told",
                      e.id, nameOf(e.base), e.pos.x, e.pos.y, e.pos.z, e.workshop, how);
            break;
        }
        case BuildChange::Moved: {
            if (e.id < kMade) {
                if (g_scrapped.count(e.id)) return;
                queue(changeOf(BuildChange::Moved, kNoPlayer, e.id, e));
            } else if (it != g_known.end()) {
                auto& k = it->second;
                if (gap(k.pos, e.pos) < 0.5f && sameTurn(k.angle, e.angle) && k.scale == e.scale) return;
                k.pos = e.pos;
                k.angle = e.angle;
                k.scale = e.scale;
                queue(changeOf(BuildChange::Moved, k.maker, k.theirs, e));
            } else {
                if (logNow())
                    LOG_I(Sync, "workshop: we moved {:08X} ({}), which only our own game has; nobody is told", e.id, nameOf(e.base));
                if (const auto own = g_own.find(e.id); own != g_own.end()) own->second.pos = e.pos;
                return;
            }
            ++g_sentMoved;
            if (logNow())
                LOG_I(Sync, "workshop: we moved {:08X} ({}) to ({:.0f}, {:.0f}, {:.0f}) ({}); the others are told", e.id,
                      nameOf(e.base), e.pos.x, e.pos.y, e.pos.z, how);
            break;
        }
        case BuildChange::Removed: {
            if (e.id < kMade) {
                if (!g_scrapped.insert(e.id).second) return;
                // The look at what our game holds as deleted can come before the game's
                // announcement is handled here: scrapped now, not before the session.
                if (g_goneBefore.erase(e.id)) ++g_lookedFirst;
                queue(changeOf(BuildChange::Removed, kNoPlayer, e.id, e));
            } else if (it != g_known.end()) {
                queue(changeOf(BuildChange::Removed, it->second.maker, it->second.theirs, e));
                forget(e.id);
            } else {
                g_own.erase(e.id);
                if (logNow())
                    LOG_I(Sync, "workshop: we scrapped or stored {:08X} ({}), which only our own game had; nobody is told", e.id,
                          nameOf(e.base));
                return;
            }
            ++g_sentRemoved;
            if (logNow())
                LOG_I(Sync, "workshop: we scrapped or stored {:08X} ({}) ({}); the others are told", e.id, nameOf(e.base), how);
            break;
        }
        default: break;
    }
}

// Puts one of ours where the others' stands. False when ours isn't there (anymore).
bool moveOurs(std::uint32_t ours, const WorkshopChange& c, const char* who) {
    auto* ref = refOf(ours);
    if (!ref) return false;
    const RE::NiPoint3 want{c.pos.x, c.pos.y, c.pos.z}, turned{c.angle.x, c.angle.y, c.angle.z};
    const auto         now = clock::now();
    const auto         at = ref->GetPosition();
    const RE::NiPoint3 angle{ref->data.angle.x, ref->data.angle.y, ref->data.angle.z};
    const bool         sameScale = !g_canScale || !c.scale || scaleOf(ref) == c.scale;
    if (auto k = g_known.find(ours); k != g_known.end()) {
        k->second.pos = want;
        k->second.angle = turned;
        if (c.scale) k->second.scale = c.scale;
        k->second.quietUntil = now + seconds(3);
    }
    if (gap(at, want) < kSameSpot * 0.25f && sameTurn(angle, turned) && sameScale) return true;
    scriptSetPosition(ref, want.x, want.y, want.z);
    scriptSetAngle(ref, turned.x * kDegrees, turned.y * kDegrees, turned.z * kDegrees);
    if (!sameScale) ref->SetScale(static_cast<float>(c.scale) / 100.f);
    // Something solid keeps its collision where it stood until it is loaded again.
    if (ref->Get3D() && g_refresh.size() < 500) g_refresh.push_back({ours, 0, now + milliseconds(400)});
    if (logNow())
        LOG_I(Sync, "workshop: {} moved {:08X} ({}) to ({:.0f}, {:.0f}, {:.0f}); ours was {:.1f} m off, moved here too", who, ours,
              nameOf(c.base), want.x, want.y, want.z, gap(at, want) / kUnitsPerMeter);
    return true;
}

void switchOff(RE::TESObjectREFR* ref, const char* who) {
    scriptEnable(ref, false);
    if (logNow()) {
        auto* base = ref->GetObjectReference();
        LOG_I(Sync, "workshop: {} scrapped {:08X} ({}); switched off here too", who, ref->GetFormID(),
              nameOf(base ? base->GetFormID() : 0));
    }
}

// One of our own save's built objects that stands where theirs stands: the same object.
std::uint32_t ownAt(const WorkshopChange& c) {
    for (const auto& [id, own] : g_own)
        if (own.base == c.base && gap(own.pos, c.pos) < kSameSpot) return id;
    if (const auto closest = objects::nearestOf(c.base, RE::NiPoint3{c.pos.x, c.pos.y, c.pos.z}, kSameSpot / kUnitsPerMeter)) {
        const auto id = closest->GetFormID();
        if (id >= kMade && !g_known.count(id) && !closest->As<RE::Actor>()) return id;
    }
    return 0;
}

enum class Tried { Done, Wait, GiveUp };

// Our copy of something another game built. Wait: not near, or its settlement isn't loaded here.
Tried placeCopy(std::uint64_t key, const WorkshopChange& c, const std::string& who) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return Tried::Wait;
    auto* baseForm = RE::TESForm::GetFormByID(c.base);
    if (!c.base || c.base >= kMade || !baseForm || !baseForm->As<RE::TESBoundObject>()) {
        LOG_W(Sync, "workshop: {} built {:08X}, whose record {:08X} is no object in our game; not shown here", who, c.ref, c.base);
        return Tried::GiveUp;
    }
    if (baseForm->Is(RE::ENUM_FORM_ID::kNPC_) || baseForm->Is(RE::ENUM_FORM_ID::kLVLN) || baseForm->Is(RE::ENUM_FORM_ID::kBNDS)) {
        // Turrets and wires: settlements.h's. A turret a guest built stands in the host's game too.
        if (g_weHost && baseForm->Is(RE::ENUM_FORM_ID::kNPC_)) settlements::hostPlaceActor(c);
        return Tried::GiveUp;
    }
    // The same coordinates mean the same place only where the same workbench stands.
    RE::TESObjectREFR* bench = c.workshop ? refOf(c.workshop) : nullptr;
    if (c.workshop && !loaded(bench)) return Tried::Wait;
    if (gap(player->GetPosition(), c.pos) > kPlaceMeters * kUnitsPerMeter) return Tried::Wait;

    Event e;
    e.what = BuildChange::Placed;
    e.base = c.base;
    e.workshop = c.workshop;
    e.pos = RE::NiPoint3{c.pos.x, c.pos.y, c.pos.z};
    e.angle = RE::NiPoint3{c.angle.x, c.angle.y, c.angle.z};
    e.scale = c.scale ? c.scale : std::uint16_t{100};

    if (const auto mine = ownAt(c)) {
        const auto own = g_own.find(mine);
        const bool wasHidden = own != g_own.end() && own->second.hidden;
        auto& k = remember(mine, c.maker, c.ref, e, false);
        k.quietUntil = clock::now() + seconds(3);
        if (wasHidden) scriptEnable(refOf(mine), true);
        ++g_adopted;
        if (logNow())
            LOG_I(Sync, "workshop: {}'s {:08X} ({}) stands where our own {:08X} stands; taken as the same object{}", who, c.ref,
                  nameOf(c.base), mine, wasHidden ? " (shown again)" : "");
        moveOurs(mine, c, who.c_str());
        return Tried::Done;
    }

    const auto placed = placeObjectAt(c.base, e.pos, e.angle);
    if (!placed) {
        if (++g_placeTries[key] < 3) return Tried::Wait;
        g_placeTries.erase(key);
        LOG_W(Sync, "workshop: the engine placed no copy of {}'s {:08X} ({}) in three tries; not shown here", who, c.ref,
              nameOf(c.base));
        return Tried::GiveUp;
    }
    g_placeTries.erase(key);
    auto* ref = refOf(placed);
    bool  tied = false;
    if (ref) {
        if (bench && g_canSetLink && g_keyword) {
            ref->SetLinkedRef(bench, g_keyword);
            tied = true;
        }
        if (g_canScale && e.scale != 100) ref->SetScale(static_cast<float>(e.scale) / 100.f);
    }
    auto& k = remember(placed, c.maker, c.ref, e, true);
    k.quietUntil = clock::now() + seconds(3);
    ++g_copies;
    if (g_weHost && bench) settlements::hostBuilt(placed, bench->GetFormID());
    if (logNow())
        LOG_I(Sync, "workshop: {} built {:08X} ({}); our copy is {:08X} at ({:.0f}, {:.0f}, {:.0f}){}", who, c.ref, nameOf(c.base),
              placed, e.pos.x, e.pos.y, e.pos.z,
              tied ? ", tied to the workbench" : "; NOT tied to a workbench (it can't be moved or scrapped here)");
    return Tried::Done;
}

std::string whoOf(const WorkshopChange& c) {
    return c.player == kNoPlayer ? std::string("earlier someone") : std::format("player {}", static_cast<int>(c.player));
}

// Placed or Moved, of an object of the world or of a built one. False: it has to wait.
bool standNow(std::uint64_t key, const WorkshopChange& c, Tried* tried = nullptr) {
    const auto who = whoOf(c);
    if (c.maker == kNoPlayer) {
        auto* ref = refOf(c.ref);
        if (!loaded(ref)) return false;
        return moveOurs(c.ref, c, who.c_str());
    }
    if (const auto it = g_localOf.find(key); it != g_localOf.end()) {
        auto* ref = refOf(it->second);
        auto* base = ref ? ref->GetObjectReference() : nullptr;
        // Still the same thing? The game hands out the ids of what was made while playing again.
        if (ref && base && (!c.base || base->GetFormID() == c.base)) return moveOurs(it->second, c, who.c_str());
        forget(it->second);
        g_localOf.erase(key);
    }
    if (!c.base) return true;  // a move of something we never had: nothing to go by
    const auto t = placeCopy(key, c, who);
    if (tried) *tried = t;
    return t != Tried::Wait;
}

// The built objects around the players: the host tells what stood before the session; a
// guest hides what only its own save had; and, where the game's announcements don't come,
// both notice here what our own character built or moved.
void scanBuilt(clock::time_point now, RE::PlayerCharacter* player) {
    const auto we = static_cast<PlayerId>(g_we.load());
    const bool host = g_weHost.load();
    const auto placing = beingPlaced();
    const auto here = benchHere(player);
    if (here && here < kMade) g_lastBench = here;
    std::unordered_map<std::uint32_t, int> untold;  // per workbench: built objects not told yet
    std::unordered_set<std::uint32_t>      benches;
    if (here && here < kMade && loaded(refOf(here))) benches.insert(here);
    int budget = 100, hidden = 0;
    const auto refs = objects::nearbyMade(kRangeMeters);
    for (const auto& r : refs) {
        auto* ref = r.get();
        const auto id = ref->GetFormID();
        if (id == placing) continue;
        const auto bench = workshopOf(ref);
        if (!bench || bench >= kMade) continue;
        auto* base = ref->GetObjectReference();
        if (!base || base->Is(RE::ENUM_FORM_ID::kBNDS)) continue;
        benches.insert(bench);
        if (const auto k = g_known.find(id); k != g_known.end()) {
            // Ours to speak for while we hold the workshop menu open and the game doesn't announce moves.
            if (g_menuOpen && !g_movedEvents.load() && now > k->second.quietUntil &&
                (gap(k->second.pos, ref->GetPosition()) > 1.f ||
                 !sameTurn(k->second.angle, RE::NiPoint3{ref->data.angle.x, ref->data.angle.y, ref->data.angle.z}))) {
                ++g_fallbacks;
                ownChange(eventOf(BuildChange::Moved, ref, bench), "seen standing elsewhere");
            }
            continue;
        }
        if (host) {
            if (budget <= 0) {
                ++untold[bench];
                continue;
            }
            --budget;
            const auto e = eventOf(BuildChange::Placed, ref, bench);
            remember(id, we, id, e, false);
            queue(changeOf(BuildChange::Placed, we, id, e));
            ++g_baselineTold;
            continue;
        }
        auto own = g_own.find(id);
        if (own == g_own.end()) {
            // It appeared while we hold the workshop menu open, in a settlement we had looked at: we built it.
            if (g_menuOpen && !g_placedEvents.load() && g_scannedBench.count(bench) && g_scans >= 2) {
                ++g_fallbacks;
                ownChange(eventOf(BuildChange::Placed, ref, bench), "seen appearing");
                continue;
            }
            if (g_own.size() >= 20000) continue;
            own = g_own.emplace(id, Own{base->GetFormID(), bench, ref->GetPosition(), false}).first;
        }
        if (g_hostWorld && g_told.count(bench) && !own->second.hidden) {
            own->second.hidden = true;
            scriptEnable(ref, false);
            ++hidden;
            ++g_hiddenCount;
        }
    }
    if (hidden)
        LOG_I(Sync, "workshop: {} objects only our own save had built here are hidden for the session (the host's settlement is "
                    "the one everyone sees; workshop_host_world = 0 keeps them)",
              hidden);
    if (host) {
        for (const auto bench : benches) {
            if (untold[bench] || g_told.count(bench) || !loaded(refOf(bench))) continue;
            g_told.insert(bench);
            WorkshopChange c;
            c.what = BuildChange::AllTold;
            c.workshop = bench;
            queue(c);
            LOG_I(Sync, "workshop: everything built at workbench {:08X} before the session has been told ({} objects so far)",
                  bench, g_baselineTold);
        }
    } else {
        for (const auto bench : benches) g_scannedBench.insert(bench);
    }
    ++g_scans;
}

// Objects of the world our game holds as deleted inside the settlement we stand in: the
// host tells them all (its save's scrapping is the truth); a guest only notices its own
// new ones here, should the game not announce them.
void scanDeleted(RE::PlayerCharacter* player) {
    const auto here = benchHere(player);
    auto* bench = here && here < kMade ? refOf(here) : nullptr;
    if (!loaded(bench)) return;
    const bool host = g_weHost.load();
    const bool ours = !host && g_menuOpen && !g_destroyedEvents.load() && g_deletedScans >= 2;
    int budget = 60;
    for (const auto& r : objects::nearbyDeleted(kRangeMeters)) {
        auto* ref = r.get();
        const auto id = ref->GetFormID();
        if (g_scrapped.count(id) || g_goneBefore.count(id)) continue;
        if (g_canArea && !RE::Workshop::IsLocationWithinBuildableArea(*bench, ref->GetPosition())) continue;
        if (host || ours) {
            if (budget-- <= 0) break;
            g_scrapped.insert(id);
            queue(changeOf(BuildChange::Removed, kNoPlayer, id, eventOf(BuildChange::Removed, ref, here)));
            if (host) ++g_baselineGone;
            else {
                ++g_sentRemoved;
                ++g_fallbacks;
            }
        } else if (g_goneBefore.size() < 40000) {
            // Gone in our own save from before, or scrapped a moment ago with the game's
            // announcement still on its way (ownChange tells that one): nothing to tell here.
            g_goneBefore.insert(id);
        }
    }
    ++g_deletedScans;
}

// Where the game doesn't announce what is scrapped: a shared object that is gone while we
// hold the workshop menu open is one we scrapped or stored.
void scanVanished(clock::time_point now) {
    if (!g_menuOpen || g_destroyedEvents.load()) return;
    std::vector<Event> gone;
    for (const auto& [id, k] : g_known) {
        if (now <= k.quietUntil) continue;
        auto* ref = refOf(id);
        if (ref && !ref->IsDisabled()) continue;
        Event e;
        e.what = BuildChange::Removed;
        e.id = id;
        e.base = k.base;
        e.workshop = k.workshop;
        e.pos = k.pos;
        gone.push_back(e);
    }
    for (const auto& e : gone) {
        ++g_fallbacks;
        ownChange(e, "seen gone");
    }
}

// Copies are placed a few at a time: a whole settlement in one frame would stall the game.
void pending(clock::time_point now, bool goneToo) {
    int tried = 0;
    for (auto it = g_pending.begin(); it != g_pending.end() && tried < 12;) {
        Tried t = Tried::Done;
        if (standNow(it->first, it->second, &t)) {
            it = g_pending.erase(it);
            if (t == Tried::Done) ++tried;  // placing is the costly part
        } else {
            ++it;
        }
    }
    for (auto it = g_goneLater.begin(); goneToo && it != g_goneLater.end();) {
        auto* ref = refOf(*it);
        if (ref && ref->IsDisabled()) {
            it = g_goneLater.erase(it);
        } else if (loaded(ref)) {
            switchOff(ref, "another player (while it was not loaded here)");
            it = g_goneLater.erase(it);
        } else {
            ++it;
        }
    }
    (void)now;
}

void refresh(clock::time_point now) {
    for (auto it = g_refresh.begin(); it != g_refresh.end();) {
        if (now < it->at) {
            ++it;
            continue;
        }
        auto* ref = refOf(it->id);
        if (!ref) {
            it = g_refresh.erase(it);
            continue;
        }
        if (it->step == 0) {
            scriptEnable(ref, false);
            it->step = 1;
            it->at = now + milliseconds(400);
            ++it;
        } else {
            scriptEnable(ref, true);
            it = g_refresh.erase(it);
        }
    }
}

// Guest: what our own building and scrapping did to the workbench's contents goes to the
// host as a change of that container; the host's contents are what counts.
void materials(clock::time_point now) {
    // Crafting counts too: a chem bench, a stove or a weapon bench in a settlement takes
    // what it needs out of the same workbench (crafting.h).
    if (g_weHost || !g_materials || !(g_menuOpen || crafting::menuOpen()) || !g_lastBench) {
        g_matBench = 0;
        return;
    }
    std::map<std::uint32_t, std::int32_t> held;
    if (!containers::sums(g_lastBench, held)) return;
    const auto activity = containers::activity();
    if (g_matBench != g_lastBench) {
        g_matBench = g_lastBench;
        g_matActivity = activity;
        g_matHeld = std::move(held);
        return;
    }
    // Our own hands or another player's word changed a container: not building.
    if (activity != g_matActivity) {
        g_matActivity = activity;
        g_matQuietUntil = now + seconds(1);
    }
    if (now < g_matQuietUntil) {
        g_matHeld = std::move(held);
        return;
    }
    int         told = 0;
    std::string what;
    const auto  tell = [&](std::uint32_t item, std::int32_t delta) {
        if (!delta || told >= 60) return;
        containers::reportOwn(g_matBench, item, delta);
        ++told;
        ++g_materialsTold;
        if (told <= 6) what += std::format("{}{:+} {}", what.empty() ? "" : ", ", delta, nameOf(item));
    };
    for (const auto& [item, n] : held) {
        const auto before = g_matHeld.find(item);
        tell(item, n - (before == g_matHeld.end() ? 0 : before->second));
    }
    for (const auto& [item, n] : g_matHeld)
        if (!held.count(item)) tell(item, -n);
    if (told && logNow())
        LOG_I(Sync, "workshop: our {} changed what workbench {:08X} holds ({}{}); the host is told",
              g_menuOpen ? "building" : "crafting", g_matBench, what,
              told > 6 ? ", ..." : "");
    g_matHeld = std::move(held);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncWorkshop;
    g_hostWorld = s.workshopHostWorld;
    g_materials = s.workshopMaterials;
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "workshop: sync_workshop 0; what players build and scrap in settlements is not shared");
        return;
    }
    const auto placed = RE::ID::Workshop::RegisterForItemPlaced;
    const auto moved = RE::ID::Workshop::RegisterForItemMoved;
    const auto destroyed = RE::ID::Workshop::RegisterForItemDestroyed;
    const bool events = known(placed) && known(moved) && known(destroyed);
    g_canLink = known(RE::ID::TESObjectREFR::GetLinkedRef);
    g_canSetLink = known(RE::ID::TESObjectREFR::SetLinkedRef);
    g_canScale = known(RE::ID::TESObjectREFR::SetScale);
    g_canFindBench = known(RE::ID::Workshop::FindNearestValidWorkshop);
    g_canArea = known(RE::ID::Workshop::IsLocationWithinBuildableArea);
    g_canPlacing = known(RE::ID::Workshop::PlacementItem) &&
                   known(RE::ID::BSPointerHandle::BSPointerHandleManagerInterface::GetSmartPointer);
    auto* form = RE::TESForm::GetFormByID(kWorkshopItemKeyword);
    g_keyword = form ? form->As<RE::BGSKeyword>() : nullptr;
    if (events) {
        RE::Workshop::RegisterForItemPlaced(&g_placedSink);
        RE::Workshop::RegisterForItemMoved(&g_movedSink);
        RE::Workshop::RegisterForItemDestroyed(&g_destroyedSink);
    }
    if (!events && !(g_canLink && g_keyword)) {
        LOG_W(Sync, "workshop: the Address Library has neither the workshop announcements (ids {}, {}, {}) nor the linked "
                    "reference (id {}); settlement building is NOT shared",
              placed.id(), moved.id(), destroyed.id(), RE::ID::TESObjectREFR::GetLinkedRef.id());
        g_on = false;
        return;
    }
    g_ready = true;
    LOG_I(Sync, "workshop: settlement building is shared (sync_workshop = 1): announcements {}, workbench link {} (keyword "
                "{:08X} {}), tying copies {}, scale {}, settlement here {}, build area {}, held object {}; host's settlement is "
                "the truth {}, materials {}",
          events ? "listened to" : "NOT available (looking instead)", g_canLink ? "read" : "NOT readable", kWorkshopItemKeyword,
          g_keyword ? "found" : "NOT found", g_canSetLink ? "yes" : "NO", g_canScale ? "yes" : "no",
          g_canFindBench ? "known" : "NOT known", g_canArea ? "known" : "not known", g_canPlacing ? "known" : "not known",
          g_hostWorld.load() ? "on" : "off", g_materials.load() ? "on" : "off");
}

std::vector<WorkshopChange> take(PlayerId we, bool host) {
    g_we = we;
    g_weHost = host;
    g_active = true;
    std::vector<WorkshopChange> out;
    std::scoped_lock lock(g_mtx);
    // A few dozen a tick at most: a big settlement told to the others takes a few seconds.
    if (g_out.size() <= 40) {
        out.swap(g_out);
    } else {
        out.assign(g_out.begin(), g_out.begin() + 40);
        g_out.erase(g_out.begin(), g_out.begin() + 40);
    }
    return out;
}

void apply(const WorkshopChange& c) {
    if (!g_on || !g_ready) return;
    const auto who = whoOf(c);
    const auto key = keyOf(c.maker, c.ref);
    switch (c.what) {
        case BuildChange::AllTold:
            if (c.workshop && g_told.insert(c.workshop).second) {
                LOG_I(Sync, "workshop: the host has told everything built at workbench {:08X}; what only our own save has "
                            "there is {}",
                      c.workshop, g_hostWorld.load() ? "hidden for the session" : "left standing (workshop_host_world = 0)");
                g_scanAt = {};
            }
            break;
        case BuildChange::Removed:
            if (!c.ref) return;
            ++g_gotRemoved;
            g_pending.erase(key);
            if (c.maker == kNoPlayer) {
                if (c.ref >= kMade) return;
                g_scrapped.insert(c.ref);
                auto* ref = refOf(c.ref);
                if (ref && ref->IsDisabled()) return;  // gone here already
                if (loaded(ref)) switchOff(ref, who.c_str());
                else if (g_goneLater.size() < 40000) g_goneLater.insert(c.ref);
                return;
            }
            if (const auto it = g_localOf.find(key); it != g_localOf.end()) {
                const auto ours = it->second;
                forget(ours);
                if (auto* ref = refOf(ours)) {
                    if (g_weHost) settlements::hostRemoved(ours, workshopOf(ref));
                    scriptEnable(ref, false);
                    scriptDelete(ref);
                    if (logNow())
                        LOG_I(Sync, "workshop: {} scrapped or stored {}:{:08X}; our {:08X} is removed", who,
                              static_cast<int>(c.maker), c.ref, ours);
                }
            }
            break;
        case BuildChange::Placed:
        case BuildChange::Moved: {
            if (!c.ref || (c.maker == kNoPlayer) != (c.ref < kMade)) return;
            ++(c.what == BuildChange::Placed ? g_gotPlaced : g_gotMoved);
            if (c.maker == kNoPlayer && (g_scrapped.count(c.ref) || g_goneBefore.count(c.ref))) return;
            // What we have is moved at once; a copy to place waits its turn (pending()).
            if ((c.maker == kNoPlayer || g_localOf.count(key)) && standNow(key, c)) {
                g_pending.erase(key);
                return;
            }
            // A move of something still waiting to be placed keeps what it is.
            auto next = c;
            if (const auto p = g_pending.find(key); p != g_pending.end() && !next.base) next.base = p->second.base;
            if (g_pending.size() < 40000 || g_pending.count(key)) g_pending[key] = next;
            break;
        }
        default: break;
    }
}

void onFrame() {
    if (!g_on || !g_ready || !g_active) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell || g_we.load() == kNoPlayer) return;
    const auto now = clock::now();
    std::vector<Event> events;
    {
        std::scoped_lock lock(g_mtx);
        events.swap(g_events);
    }
    std::vector<Event> early;
    for (const auto& e : events) {
        if (e.what == BuildChange::Removed) {
            // A moment later it has to be gone: "destroyed" must mean scrapped or stored,
            // not something that still stands there (broken in an attack, say).
            if (now - e.at < milliseconds(150)) {
                early.push_back(e);
                continue;
            }
            if (auto* ref = refOf(e.id); ref && !ref->IsDisabled()) {
                if (logNow())
                    LOG_I(Sync, "workshop: the game announced {:08X} ({}) as destroyed, but it still stands; nobody is told", e.id,
                          nameOf(e.base));
                continue;
            }
        }
        ownChange(e, "announced by the game");
    }
    if (!early.empty()) {
        std::scoped_lock lock(g_mtx);
        g_events.insert(g_events.begin(), early.begin(), early.end());
    }

    auto* ui = RE::UI::GetSingleton();
    g_menuOpen = ui && ui->GetMenuOpen("WorkshopMenu");
    if (now - g_scanAt >= (g_menuOpen ? milliseconds(500) : milliseconds(2000))) {
        g_scanAt = now;
        if (g_canLink && g_keyword) {
            scanBuilt(now, player);
            scanVanished(now);
        }
        if (g_canFindBench) scanDeleted(player);
    }
    if (now - g_pendingAt >= milliseconds(250)) {
        g_pendingAt = now;
        pending(now, ++g_pendingRuns % 4 == 0);
    }
    if (!g_refresh.empty()) refresh(now);
    if (now - g_matAt >= milliseconds(250)) {
        g_matAt = now;
        materials(now);
    }
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        if (g_sentPlaced || g_sentMoved || g_sentRemoved || g_baselineTold || g_baselineGone || g_gotPlaced || g_gotMoved ||
            g_gotRemoved || g_hiddenCount)
            LOG_I(Sync, "workshop: so far ours told: {} built, {} moved, {} scrapped or stored ({} noticed by looking); host's "
                        "settlement told: {} standing, {} scrapped; heard: {} built, {} moved, {} gone; {} copies placed, {} taken "
                        "as our own, {} of our own hidden, {} waiting, {} shared objects known; game announcements {}/{}/{}; "
                        "{} material changes told; {} scrapped ones seen gone before the game announced them",
                  g_sentPlaced, g_sentMoved, g_sentRemoved, g_fallbacks, g_baselineTold, g_baselineGone, g_gotPlaced, g_gotMoved,
                  g_gotRemoved, g_copies, g_adopted, g_hiddenCount, g_pending.size() + g_goneLater.size(), g_known.size(),
                  g_placedEvents.load(), g_movedEvents.load(), g_destroyedEvents.load(), g_materialsTold, g_lookedFirst);
    }
}

bool tied(RE::TESObjectREFR* ref) { return g_on && g_ready && workshopOf(ref) != 0; }

bool partyName(std::uint32_t ours, PlayerId& maker, std::uint32_t& theirs) {
    if (!ours) return false;
    if (ours < kMade) {
        maker = kNoPlayer;
        theirs = ours;
        return true;
    }
    const auto it = g_known.find(ours);
    if (it == g_known.end()) return false;
    maker = it->second.maker;
    theirs = it->second.theirs;
    return true;
}

std::uint32_t oursOf(PlayerId maker, std::uint32_t theirs) {
    if (maker == kNoPlayer) return theirs < kMade ? theirs : 0;
    const auto it = g_localOf.find(keyOf(maker, theirs));
    return it == g_localOf.end() ? 0 : it->second;
}

void adopt(PlayerId maker, std::uint32_t theirs, std::uint32_t ours, std::uint32_t base, std::uint32_t workshop) {
    if (!g_on || !g_ready || maker == kNoPlayer || !theirs || !ours) return;
    auto* ref = refOf(ours);
    if (!ref) return;
    auto e = eventOf(BuildChange::Placed, ref, workshop);
    if (base) e.base = base;
    auto& k = remember(ours, maker, theirs, e, true);
    k.quietUntil = clock::now() + seconds(3);
    g_pending.erase(keyOf(maker, theirs));
}

bool announce(RE::TESObjectREFR* ref, std::uint32_t bench) {
    if (!g_on || !g_ready || !ref || g_we.load() == kNoPlayer) return false;
    const auto id = ref->GetFormID();
    if (id < kMade || g_known.count(id)) return false;
    ownChange(eventOf(BuildChange::Placed, ref, bench), "a wire");
    return g_known.count(id) != 0;
}

bool announceGone(std::uint32_t ours) {
    const auto it = g_known.find(ours);
    if (!g_on || !g_ready || ours < kMade || it == g_known.end()) return false;
    Event e;
    e.what = BuildChange::Removed;
    e.id = ours;
    e.base = it->second.base;
    e.workshop = it->second.workshop;
    ownChange(e, "a wire that is gone");
    return true;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> sharedBuilt() {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
    out.reserve(g_known.size());
    for (const auto& [ours, k] : g_known) out.emplace_back(ours, k.base);
    return out;
}

std::uint32_t benchOf(RE::TESObjectREFR* ref) { return g_on && g_ready ? workshopOf(ref) : 0; }

bool tie(RE::TESObjectREFR* ref, std::uint32_t bench) {
    auto* b = bench ? refOf(bench) : nullptr;
    if (!ref || !b || !g_canSetLink || !g_keyword) return false;
    ref->SetLinkedRef(b, g_keyword);
    return true;
}

std::uint32_t benchAt(RE::Actor* actor) {
    if (!g_canFindBench || !actor || !actor->parentCell) return 0;
    auto* bench = RE::Workshop::FindNearestValidWorkshop(*actor);
    return bench ? bench->GetFormID() : 0;
}

void clear() {
    g_active = false;
    int shown = 0;
    for (const auto& [id, own] : g_own)
        if (own.hidden)
            if (auto* ref = refOf(id); ref && ref->IsDisabled()) shown += scriptEnable(ref, true);
    if (shown) LOG_I(Sync, "workshop: the session is over; {} objects of our own save that were hidden are shown again", shown);
    g_known.clear();
    g_localOf.clear();
    g_own.clear();
    g_scrapped.clear();
    g_goneBefore.clear();
    g_told.clear();
    g_scannedBench.clear();
    g_pending.clear();
    g_placeTries.clear();
    g_goneLater.clear();
    g_refresh.clear();
    g_matBench = 0;
    g_matHeld.clear();
    g_scans = 0;
    g_deletedScans = 0;
    g_lastBench = 0;
    g_we = kNoPlayer;
    std::scoped_lock lock(g_mtx);
    g_events.clear();
    g_out.clear();
}

}  // namespace wp::plugin::workshop
