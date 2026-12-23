#include "furniture.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crash_log.h"
#include "npcs.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::furniture {
namespace {

using clock = std::chrono::steady_clock;
constexpr const char* kLocksFile = "Data/F4SE/Plugins/WastelandParty-locks.txt";
constexpr float kFindMeters = 4.f;      // a station built in a settlement: the same record this close counts
constexpr float kLeftMeters = 4.f;      // our character this far from its furniture: it got up without telling

std::atomic<bool> g_sync{true}, g_lock{true}, g_installed{false}, g_suits{true}, g_suitAnim{true};

// Power armor. g_suitEnter: the frame our character just started getting into (from the
// furniture event, any thread). g_suitNow: what ownSuit() last said (game thread).
// The atomics answer suitTransfer() on whatever thread the container event comes.
// Getting in takes long: 9.4 s from the furniture event to "in" in the Dec 22 test, where
// the old 8 s let go of the suit for a second and a half in the middle of it.
constexpr auto kSuitEnterWindow = std::chrono::seconds(15);
constexpr auto kSuitRecentWindow = std::chrono::seconds(10);  // pieces go back into the frame on the way out
constexpr std::int64_t kSuitLeaveMs = 6000;  // the way out took 3.4 s in the Dec 22 test
struct SuitEnter {
    Seat              seat;
    clock::time_point at{};
    bool              confirmed = true;  // false: only the key press on the frame so far
};
// Getting in starts at the key press: putting in a fusion core and stepping up come before
// the game's furniture event (2.8 s before, Dec 22 test), and the others' stand-in should
// start then too. A press that brings no furniture event in this time was no way in.
constexpr auto kSuitPressWindow = std::chrono::seconds(6);
constexpr auto kSuitPressLook = std::chrono::milliseconds(300);  // a transfer opens its menu by then
struct SuitPress {
    std::uint32_t     ref = 0;
    clock::time_point at{};
};
SuitPress g_suitPress;  // game thread
SuitEnter g_suitEnter;  // under g_ownMtx
Seat      g_suitNow;    // game thread
std::uint64_t g_suitIns = 0, g_suitOuts = 0;
std::atomic<std::uint32_t> g_suitEnterId{0}, g_suitNowId{0}, g_suitRecentId{0}, g_suitPressedId{0};
std::atomic<std::int64_t>  g_suitEnterAt{0}, g_suitRecentAt{0};  // steady clock, ms

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(clock::now().time_since_epoch()).count();
}

// Our own character's furniture, from the game's event (any thread) and checked on the game thread.
std::mutex g_ownMtx;
Seat       g_own;
std::uint64_t g_enters = 0, g_exits = 0, g_skipped = 0;
std::vector<User>                 g_talkers;   // game thread: NPCs other players talk to (setTalkers)
std::unordered_set<std::uint32_t> g_talkRefs;  // game thread: which blocked references are such NPCs
std::atomic<std::uint32_t> g_activated{0};  // a reference our character just tried to use (0 = none)

// Game thread only.
std::unordered_map<std::uint32_t, std::string> g_blocked;  // our references blocked now -> who is on it
std::set<std::uint32_t>                        g_stale;     // blocked in an earlier session, to lift
// Frames of ours switched off because their player wears the suit and its stand-in would
// not get in (hideSuit), and those a save kept so from an earlier session.
std::set<std::uint32_t> g_hidden, g_staleHidden;
std::uint64_t           g_hides = 0, g_shows = 0;
clock::time_point g_staleAt{};
int               g_staleTries = 0;
std::uint64_t     g_blocks = 0, g_unblocks = 0, g_refused = 0;

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;

std::string describe(const RE::TESObjectREFR* ref) {
    if (!ref) return "none";
    const auto* base = ref->GetObjectReference();
    const auto name = base ? RE::TESFullName::GetFullName(*base) : std::string_view{};
    return std::format("{:08X} ('{}', record {:08X})", ref->GetFormID(), name.empty() ? "?" : std::string(name),
                       base ? base->GetFormID() : 0u);
}

bool isFrame(const RE::TESObjectREFR* ref) {
    if (!ref || const_cast<RE::TESObjectREFR*>(ref)->As<RE::Actor>()) return false;
    auto* base = const_cast<RE::TESObjectREFR*>(ref)->GetObjectReference();
    auto* furn = base ? base->As<RE::TESFurniture>() : nullptr;
    if (!furn) return false;
    static const RE::BGSKeyword* powerArmor = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("FurnitureTypePowerArmor");
    return powerArmor && static_cast<RE::BGSKeywordForm*>(furn)->HasKeyword(powerArmor);
}

// Power armor is furniture to the game, but a suit is worn, not sat in: it has its own
// path (ownSuit). Seats on an actor (the Vertibird) are left alone too.
bool counts(RE::TESObjectREFR* ref) {
    if (!ref || ref->As<RE::Actor>()) return false;
    auto* base = ref->GetObjectReference();
    auto* furn = base ? base->As<RE::TESFurniture>() : nullptr;
    if (!furn) return false;
    return !isFrame(ref);
}

void writeLocks() {
    std::ofstream out(kLocksFile, std::ios::trunc);
    if (!out) return;
    out << "; WastelandParty: furniture blocked because another player was using it. Lifted after the next load.\n";
    out << "; \"hidden\": a power armor frame switched off while its player wore the suit. Switched on again too.\n";
    std::set<std::uint32_t> all;
    for (const auto& [id, who] : g_blocked) all.insert(id);
    all.insert(g_stale.begin(), g_stale.end());
    all.insert(g_hidden.begin(), g_hidden.end());
    all.insert(g_staleHidden.begin(), g_staleHidden.end());
    for (const auto id : all)
        out << std::format("{:08X}{}\n", id, g_hidden.contains(id) || g_staleHidden.contains(id) ? " hidden" : "");
}

std::set<std::uint32_t> readLocks(std::set<std::uint32_t>& hidden) {
    std::set<std::uint32_t> ids;
    std::ifstream in(kLocksFile);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == ';') continue;
        try {
            if (const auto id = static_cast<std::uint32_t>(std::stoul(line, nullptr, 16))) {
                ids.insert(id);
                if (line.find("hidden") != std::string::npos) hidden.insert(id);
            }
        } catch (...) {
        }
    }
    return ids;
}

// Any thread: our character is on its way out of this frame (still noted as in it while
// the game says it is not, or out of it a moment ago).
bool leavingSuit(std::uint32_t frame) {
    if (frame == g_suitNowId.load(std::memory_order_relaxed) && !g_suitEnterId.load(std::memory_order_relaxed) &&
        frame != g_suitPressedId.load(std::memory_order_relaxed))
        return true;
    return frame == g_suitRecentId.load(std::memory_order_relaxed) &&
           nowMs() - g_suitRecentAt.load(std::memory_order_relaxed) < kSuitLeaveMs;
}

class FurnitureSink final : public RE::BSTEventSink<RE::TESFurnitureEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESFurnitureEvent& e,
                                          RE::BSTEventSource<RE::TESFurnitureEvent>*) override {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || e.actor.get() != player) return RE::BSEventNotifyControl::kContinue;
        auto* target = e.targetFurniture.get();
        std::scoped_lock lock(g_ownMtx);
        // kEnter is 0, so IsEnter() is true for every event: an exit is told by IsExit().
        if (!e.IsExit()) {
            if (target && isFrame(target)) {
                if (inPowerArmor(player)) {
                    LOG_D(Sync, "power armor: furniture event for {} while we are in a suit; left alone", describe(target));
                } else if (leavingSuit(target->GetFormID())) {
                    // Getting out plays in the frame too: the game sends this same event for
                    // it (Dec 22 test: 36 ms after "out"). Not a new way in.
                    LOG_D(Sync, "power armor: furniture event for {} as we get out of it; left alone", describe(target));
                } else if (g_suits.load(std::memory_order_relaxed)) {
                    g_suitEnter = {{target->GetFormID(), target->GetObjectReference()->GetFormID()}, clock::now()};
                    g_suitEnterId.store(target->GetFormID(), std::memory_order_relaxed);
                    g_suitEnterAt.store(nowMs(), std::memory_order_relaxed);
                    LOG_I(Sync, "power armor: we are getting into {}", describe(target));
                } else {
                    ++g_skipped;
                    LOG_D(Sync, "power armor: we are getting into {}: not shared (sync_power_armor 0)", describe(target));
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            if (!counts(target)) {
                ++g_skipped;
                LOG_D(Sync, "furniture: we went into {}: not shared (power armor, a seat on an actor, not furniture)",
                      describe(target));
                return RE::BSEventNotifyControl::kContinue;
            }
            ++g_enters;
            g_own = {target->GetFormID(), target->GetObjectReference()->GetFormID()};
            LOG_I(Sync, "furniture: we went into {}", describe(target));
        } else {
            if (target && isFrame(target)) {
                // Getting out is read from the game's own "in power armor" test (ownSuit);
                // the event is only logged, to see when it comes.
                LOG_D(Sync, "power armor: the game says our character left the frame {} (furniture exit)", describe(target));
                return RE::BSEventNotifyControl::kContinue;
            }
            ++g_exits;
            if (g_own.ref) LOG_I(Sync, "furniture: we got up from {}", describe(target));
            g_own = {};
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
FurnitureSink g_furnitureSink;

class ActivateSink final : public RE::BSTEventSink<RE::TESActivateEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent& e,
                                          RE::BSTEventSource<RE::TESActivateEvent>*) override {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player && e.actionRef.get() == player && e.objectActivated)
            g_activated.store(e.objectActivated->GetFormID(), std::memory_order_relaxed);
        return RE::BSEventNotifyControl::kContinue;
    }
};
ActivateSink g_activateSink;

template <class Event, class Sink>
bool listen(std::uint64_t id, std::uintptr_t address, Sink& sink, const char* what) {
    if (!crash_log::knowsId(id) || !rtti::inGameImage(address)) {
        LOG_W(Sync, "furniture: the Address Library has no {} event (id {})", what, id);
        return false;
    }
    auto* source = Event::GetEventSource();
    if (!source) {
        LOG_W(Sync, "furniture: the game gave no {} event source", what);
        return false;
    }
    source->RegisterSink(&sink);
    return true;
}

void block(std::uint32_t id, bool on) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    // BlockActivation(abBlocked, abHideActivateText): the prompt stays, so trying it tells who is on it.
    const bool sent = ref && scriptBlockActivation(ref, on, false);
    if (!sent) ++g_refused;
    LOG_I(Sync, "furniture: {} {}: {}", on ? "blocked" : "unblocked", ref ? describe(ref) : std::format("{:08X}", id),
          sent ? "call sent" : "call NOT sent");
}

}  // namespace

void configure(const Settings& s) {
    g_sync = s.syncFurniture;
    g_lock = s.furnitureLock;
    g_suits = s.syncPowerArmor;
    g_suitAnim = s.powerArmorAnimated;
}

bool syncOn() { return g_sync.load(std::memory_order_relaxed); }
bool lockOn() { return g_lock.load(std::memory_order_relaxed); }
bool inPowerArmorKnown();

bool powerArmorOn() { return g_suits.load(std::memory_order_relaxed) && inPowerArmorKnown(); }
bool powerArmorAnimated() { return g_suitAnim.load(std::memory_order_relaxed); }

bool isPowerArmor(const RE::TESObjectREFR* ref) { return isFrame(ref); }
bool isSeat(RE::TESObjectREFR* ref) { return counts(ref); }

bool inPowerArmorKnown() {
    static const bool known = [] {
        const auto id = RE::ID::PowerArmor::ActorInPowerArmor;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok) LOG_W(Sync, "power armor: the Address Library has no 'actor in power armor' test (id {}); suits are not shared",
                       id.id());
        return ok;
    }();
    return known;
}

bool inPowerArmor(const RE::Actor* actor) {
    if (!actor || !inPowerArmorKnown()) return false;
    return RE::PowerArmor::ActorInPowerArmor(*actor);
}

Seat ownSuit() {
    if (!powerArmorOn()) return {};
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return {};
    const auto now = clock::now();
    const bool in = inPowerArmor(player);
    SuitEnter enter;
    {
        std::scoped_lock lock(g_ownMtx);
        enter = g_suitEnter;
    }
    Seat want;
    static bool wasIn = false;  // game thread
    auto forgetEnter = [&] {
        std::scoped_lock lock(g_ownMtx);
        if (g_suitEnter.seat.ref == enter.seat.ref) g_suitEnter = {};
        g_suitEnterId.store(0, std::memory_order_relaxed);
        g_suitPressedId.store(0, std::memory_order_relaxed);
        enter = {};
    };
    if (in) {
        wasIn = true;
        // The frame we got into; a save loaded in a suit has no event, so the game's own
        // note of the last suit used is the other way to know it.
        if (enter.seat.ref) {
            want = enter.seat;
        } else if (auto frame = player->lastUsedPowerArmor.get(); frame && isFrame(frame.get())) {
            want = {frame->GetFormID(), frame->GetObjectReference()->GetFormID()};
        } else if (g_suitNow.ref) {
            want = g_suitNow;
        }
    } else {
        if (wasIn) {  // just got out
            wasIn = false;
            forgetEnter();
        }
        const auto window = enter.confirmed ? std::chrono::duration_cast<clock::duration>(kSuitEnterWindow)
                                            : std::chrono::duration_cast<clock::duration>(kSuitPressWindow);
        if (enter.seat.ref && now - enter.at < window) want = enter.seat;  // climbing in
        else if (enter.seat.ref) {
            LOG_I(Sync, "power armor: we started into {:08X} but were never in it{}; counted as out", enter.seat.ref,
                  enter.confirmed ? "" : " (a key press on the frame that led to nothing)");
            forgetEnter();
        }
    }
    if (want.ref != g_suitNow.ref) {
        if (g_suitNow.ref) {
            ++g_suitOuts;
            g_suitRecentId.store(g_suitNow.ref, std::memory_order_relaxed);
            g_suitRecentAt.store(nowMs(), std::memory_order_relaxed);
            LOG_I(Sync, "power armor: we are out of {:08X}", g_suitNow.ref);
        }
        if (want.ref) {
            ++g_suitIns;
            auto* form = RE::TESForm::GetFormByID(want.ref);
            LOG_I(Sync, "power armor: we are {} {}", in ? "in" : "getting into",
                  describe(form ? form->As<RE::TESObjectREFR>() : nullptr));
        }
        g_suitNow = want;
        g_suitNowId.store(want.ref, std::memory_order_relaxed);
    }
    return g_suitNow;
}

std::uint32_t ownSuitId() { return g_suitNowId.load(std::memory_order_relaxed); }

bool suitTransfer(std::uint32_t container) {
    if (!container) return false;
    if (container == g_suitNowId.load(std::memory_order_relaxed)) return true;
    const auto now = nowMs();
    if (container == g_suitEnterId.load(std::memory_order_relaxed) &&
        now - g_suitEnterAt.load(std::memory_order_relaxed) <
            std::chrono::duration_cast<std::chrono::milliseconds>(kSuitEnterWindow).count())
        return true;
    return container == g_suitRecentId.load(std::memory_order_relaxed) &&
           now - g_suitRecentAt.load(std::memory_order_relaxed) <
               std::chrono::duration_cast<std::chrono::milliseconds>(kSuitRecentWindow).count();
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_sync && !g_lock && !g_suits) {
        LOG_I(Sync, "furniture: sync_furniture 0, furniture_lock 0 and sync_power_armor 0; furniture is not shared");
        return;
    }
    const auto fid = RE::ID::TESFurnitureEvent::GetEventSource;
    if (!listen<RE::TESFurnitureEvent>(fid.id(), fid.address(), g_furnitureSink, "furniture")) {
        LOG_W(Sync, "furniture: the others won't see our character at stations, chairs or beds, and won't be kept off them");
        return;
    }
    const auto aid = RE::ID::TESActivateEvent::GetEventSource;
    const bool told = listen<RE::TESActivateEvent>(aid.id(), aid.address(), g_activateSink, "activate");
    LOG_I(Sync, "furniture: watching our character go into and out of furniture (sync_furniture {}, furniture_lock {}, "
                "sync_power_armor {}{}{})",
          g_sync.load(), g_lock.load(), g_suits.load(), g_suits && !inPowerArmorKnown() ? " but NOT available" : "",
          told ? "" : "; trying blocked furniture won't say who is on it");
}

void afterLoad() {
    g_staleHidden.clear();
    g_stale = readLocks(g_staleHidden);
    g_hidden.clear();  // the loaded save has its own word on them
    g_staleTries = 0;
    g_staleAt = clock::now() + std::chrono::seconds(3);
    if (!g_stale.empty())
        LOG_I(Sync, "furniture: {} blocks from an earlier session to lift ({} of them power armor frames to switch on again)",
              g_stale.size(), g_staleHidden.size());
    std::scoped_lock lock(g_ownMtx);
    g_own = {};  // a loaded save starts standing; the event says when that isn't so
    g_suitEnter = {};
    g_suitEnterId.store(0, std::memory_order_relaxed);
}

Seat own() {
    std::scoped_lock lock(g_ownMtx);
    if (!g_own.ref) return {};
    // A missed "got up" (a load door, a scene): far from it means not on it.
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(g_own.ref);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (player && ref) {
        const auto a = player->GetPosition();
        const auto b = ref->GetPosition();
        if (std::hypot(a.x - b.x, a.y - b.y) > kLeftMeters * 70.f || ref->parentCell != player->parentCell) {
            LOG_I(Sync, "furniture: we are {:.0f} m from {} without having got up: counted as up",
                  std::hypot(a.x - b.x, a.y - b.y) / 70.f, describe(ref));
            g_own = {};
        }
    }
    return g_own;
}

RE::TESObjectREFR* findOurs(std::uint32_t id, std::uint32_t base, const Vec3& near) {
    if (!id) return nullptr;
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (ref && ref->Get3D() && !ref->IsDisabled() && !ref->IsDeleted()) {
        const auto* b = ref->GetObjectReference();
        if (b && (!base || b->GetFormID() == base)) return ref;
    }
    auto found = objects::nearestOf(base, RE::NiPoint3(near.x, near.y, near.z), kFindMeters);
    return found.get();  // still referenced by the cell
}

RE::TESObjectREFR* findSuit(std::uint32_t id, std::uint32_t base, const Vec3& near) {
    if (!id) return nullptr;
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (ref && !ref->IsDeleted() && isFrame(ref)) {
        const auto* b = ref->GetObjectReference();
        if (b && (!base || b->GetFormID() == base)) return ref;
    }
    auto found = objects::nearestOf(base, RE::NiPoint3(near.x, near.y, near.z), kFindMeters);
    return found && isFrame(found.get()) ? found.get() : nullptr;
}

void setTalkers(const std::vector<User>& talkers) { g_talkers = talkers; }

void setUsers(const std::vector<User>& users) {
    std::unordered_map<std::uint32_t, std::string> want;
    if (lockOn())
        for (const auto& u : users)
            if (u.ref) want.emplace(u.ref, u.name);
    // NPCs another player is talking to (talks.h). One the session keeps blocked anyway
    // (the host's companions on a guest) is not ours to block or to free.
    g_talkRefs.clear();
    for (const auto& t : g_talkers) {
        if (!t.ref || npcs::companionBlocked(t.ref)) continue;
        if (want.emplace(t.ref, t.name).second) g_talkRefs.insert(t.ref);
    }
    bool changed = false;
    for (auto it = g_blocked.begin(); it != g_blocked.end();) {
        if (want.contains(it->first)) {
            ++it;
            continue;
        }
        if (!npcs::companionBlocked(it->first)) block(it->first, false);
        ++g_unblocks;
        it = g_blocked.erase(it);
        changed = true;
    }
    for (const auto& [id, who] : want) {
        auto [it, added] = g_blocked.try_emplace(id, who);
        it->second = who;
        if (!added) continue;
        g_stale.erase(id);
        block(id, true);
        ++g_blocks;
        changed = true;
    }
    if (changed) writeLocks();
}

void hideSuit(std::uint32_t id, bool hidden) {
    if (!id || hidden == g_hidden.contains(id)) return;
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    const bool sent = ref && scriptEnable(ref, !hidden);
    if (hidden) {
        g_hidden.insert(id);
        ++g_hides;
    } else {
        g_hidden.erase(id);
        ++g_shows;
    }
    LOG_I(Sync, "power armor: our frame {} is switched {}: {}", ref ? describe(ref) : std::format("{:08X}", id),
          hidden ? "off (its player wears the suit, and its stand-in here does not)" : "on again",
          sent ? "call sent" : "call NOT sent");
    writeLocks();
}

bool suitHidden(std::uint32_t id) { return g_hidden.contains(id); }

void clear() {
    for (const auto id : std::set<std::uint32_t>(g_hidden)) hideSuit(id, false);
    g_talkers.clear();
    g_talkRefs.clear();
    if (g_blocked.empty()) return;
    for (const auto& [id, who] : g_blocked)
        if (!npcs::companionBlocked(id)) block(id, false);
    g_unblocks += g_blocked.size();
    g_blocked.clear();
    writeLocks();
}

void frame() {
    // Trying furniture someone else is on: say who.
    if (const auto tried = g_activated.exchange(0, std::memory_order_relaxed)) {
        if (const auto it = g_blocked.find(tried); it != g_blocked.end()) {
            const auto text = std::format("{} is {}", it->second.empty() ? "Another player" : it->second,
                                          g_talkRefs.contains(tried) ? "talking to them" : "using this");
            RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
            LOG_I(Sync, "furniture: we tried {:08X}, which {} is using", tried, it->second);
        } else if (g_suits.load(std::memory_order_relaxed)) {
            auto* form = RE::TESForm::GetFormByID(tried);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (ref && isFrame(ref) && player && !inPowerArmor(player) && !leavingSuit(tried))
                g_suitPress = {tried, clock::now() + kSuitPressLook};
        }
    }
    // A key press on a free frame a moment ago: unless it opened the frame's inventory, our
    // character is getting in (core first, when the frame has none).
    if (g_suitPress.ref && clock::now() >= g_suitPress.at) {
        const auto id = std::exchange(g_suitPress.ref, 0u);
        auto* form = RE::TESForm::GetFormByID(id);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        const bool menu = ui && (ui->GetMenuOpen("ContainerMenu") || ui->GetMenuOpen("PipboyMenu"));
        std::scoped_lock lock(g_ownMtx);
        if (ref && isFrame(ref) && player && !inPowerArmor(player) && !menu && !g_suitEnter.seat.ref &&
            !g_blocked.contains(id)) {
            g_suitEnter = {{id, ref->GetObjectReference()->GetFormID()}, clock::now(), false};
            g_suitPressedId.store(id, std::memory_order_relaxed);
            LOG_I(Sync, "power armor: we pressed the key on {}: getting in starts now (the game's own word comes later)",
                  describe(ref));
        } else if (ref) {
            LOG_D(Sync, "power armor: key press on {} not counted as getting in ({})", describe(ref),
                  menu ? "a menu opened" : "in a suit, blocked, or already getting in");
        }
    }
    // Blocks a save kept from an earlier session: lifted once their references are there.
    const auto now = clock::now();
    if (!g_stale.empty() && now >= g_staleAt) {
        g_staleAt = now + std::chrono::seconds(2);
        bool changed = false;
        for (auto it = g_stale.begin(); it != g_stale.end();) {
            auto* form = RE::TESForm::GetFormByID(*it);
            if (g_blocked.contains(*it) || !form || !form->As<RE::TESObjectREFR>()) {
                ++it;
                continue;
            }
            block(*it, false);
            if (g_staleHidden.erase(*it)) {
                auto* frame = form->As<RE::TESObjectREFR>();
                const bool sent = isFrame(frame) && frame->IsDisabled() && scriptEnable(frame, true);
                LOG_I(Sync, "power armor: {} was switched off in an earlier session: {}", describe(frame),
                      sent ? "switched on again" : "left as it is (on already, or not a frame)");
            }
            it = g_stale.erase(it);
            changed = true;
        }
        // References that never turn up (another save, a removed mod): forgotten after a minute.
        if (++g_staleTries >= 30 && !g_stale.empty()) {
            LOG_I(Sync, "furniture: {} old blocks not found in this game; forgotten", g_stale.size());
            g_stale.clear();
            g_staleHidden.clear();
            changed = true;
        }
        if (changed) writeLocks();
    }
    static clock::time_point debugAt{};
    if (now < debugAt) return;
    debugAt = now + std::chrono::milliseconds(500);
    std::vector<std::string> lines;
    {
        std::scoped_lock lock(g_ownMtx);
        lines.push_back(std::format("furniture: ours {}; went in {} times, got up {}, not shared {}",
                                    g_own.ref ? std::format("{:08X}", g_own.ref) : std::string("none"), g_enters,
                                    g_exits, g_skipped));
    }
    lines.push_back(std::format("power armor: ours {}; got in {} times, out {}{}; frames switched off here now {} (off {} times, on {})",
                                g_suitNow.ref ? std::format("{:08X}", g_suitNow.ref) : std::string("none"), g_suitIns,
                                g_suitOuts, powerArmorOn() ? "" : " (not shared)", g_hidden.size(), g_hides, g_shows));
    std::string blocked;
    for (const auto& [id, who] : g_blocked) blocked += std::format("{}{:08X} ({})", blocked.empty() ? "" : ", ", id, who);
    lines.push_back(std::format("furniture: blocked here {}; blocks {}, unblocks {}, calls not sent {}, old to lift {}",
                                blocked.empty() ? "none" : blocked, g_blocks, g_unblocks, g_refused, g_stale.size()));
    std::scoped_lock lock(g_debugMtx);
    g_debug = std::move(lines);
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::furniture
