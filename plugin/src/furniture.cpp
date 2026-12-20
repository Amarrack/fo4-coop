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
#include <vector>

#include "crash_log.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::furniture {
namespace {

using clock = std::chrono::steady_clock;
constexpr const char* kLocksFile = "Data/F4SE/Plugins/WastelandParty-locks.txt";
constexpr float kFindMeters = 4.f;      // a station built in a settlement: the same record this close counts
constexpr float kLeftMeters = 4.f;      // our character this far from its furniture: it got up without telling

std::atomic<bool> g_sync{true}, g_lock{true}, g_installed{false};

// Our own character's furniture, from the game's event (any thread) and checked on the game thread.
std::mutex g_ownMtx;
Seat       g_own;
std::uint64_t g_enters = 0, g_exits = 0, g_skipped = 0;
std::atomic<std::uint32_t> g_activated{0};  // a reference our character just tried to use (0 = none)

// Game thread only.
std::unordered_map<std::uint32_t, std::string> g_blocked;  // our references blocked now -> who is on it
std::set<std::uint32_t>                        g_stale;     // blocked in an earlier session, to lift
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

// Power armor is furniture to the game, but getting into a suit is its own work; seats on
// an actor (the Vertibird) are left alone too.
bool counts(RE::TESObjectREFR* ref) {
    if (!ref || ref->As<RE::Actor>()) return false;
    auto* base = ref->GetObjectReference();
    auto* furn = base ? base->As<RE::TESFurniture>() : nullptr;
    if (!furn) return false;
    static const RE::BGSKeyword* powerArmor = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("FurnitureTypePowerArmor");
    if (powerArmor && static_cast<RE::BGSKeywordForm*>(furn)->HasKeyword(powerArmor)) return false;
    return true;
}

void writeLocks() {
    std::ofstream out(kLocksFile, std::ios::trunc);
    if (!out) return;
    out << "; WastelandParty: furniture blocked because another player was using it. Lifted after the next load.\n";
    for (const auto& [id, who] : g_blocked) out << std::format("{:08X}\n", id);
    for (const auto id : g_stale) out << std::format("{:08X}\n", id);
}

std::set<std::uint32_t> readLocks() {
    std::set<std::uint32_t> ids;
    std::ifstream in(kLocksFile);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == ';') continue;
        try {
            if (const auto id = static_cast<std::uint32_t>(std::stoul(line, nullptr, 16))) ids.insert(id);
        } catch (...) {
        }
    }
    return ids;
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
}

bool syncOn() { return g_sync.load(std::memory_order_relaxed); }
bool lockOn() { return g_lock.load(std::memory_order_relaxed); }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_sync && !g_lock) {
        LOG_I(Sync, "furniture: sync_furniture 0 and furniture_lock 0; furniture is not shared");
        return;
    }
    const auto fid = RE::ID::TESFurnitureEvent::GetEventSource;
    if (!listen<RE::TESFurnitureEvent>(fid.id(), fid.address(), g_furnitureSink, "furniture")) {
        LOG_W(Sync, "furniture: the others won't see our character at stations, chairs or beds, and won't be kept off them");
        return;
    }
    const auto aid = RE::ID::TESActivateEvent::GetEventSource;
    const bool told = listen<RE::TESActivateEvent>(aid.id(), aid.address(), g_activateSink, "activate");
    LOG_I(Sync, "furniture: watching our character go into and out of furniture (sync_furniture {}, furniture_lock {}{})",
          g_sync.load(), g_lock.load(), told ? "" : "; trying blocked furniture won't say who is on it");
}

void afterLoad() {
    g_stale = readLocks();
    g_staleTries = 0;
    g_staleAt = clock::now() + std::chrono::seconds(3);
    if (!g_stale.empty()) LOG_I(Sync, "furniture: {} blocks from an earlier session to lift", g_stale.size());
    std::scoped_lock lock(g_ownMtx);
    g_own = {};  // a loaded save starts standing; the event says when that isn't so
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

void setUsers(const std::vector<User>& users) {
    std::unordered_map<std::uint32_t, std::string> want;
    if (lockOn())
        for (const auto& u : users)
            if (u.ref) want.emplace(u.ref, u.name);
    bool changed = false;
    for (auto it = g_blocked.begin(); it != g_blocked.end();) {
        if (want.contains(it->first)) {
            ++it;
            continue;
        }
        block(it->first, false);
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

void clear() {
    if (g_blocked.empty()) return;
    for (const auto& [id, who] : g_blocked) block(id, false);
    g_unblocks += g_blocked.size();
    g_blocked.clear();
    writeLocks();
}

void frame() {
    // Trying furniture someone else is on: say who.
    if (const auto tried = g_activated.exchange(0, std::memory_order_relaxed)) {
        if (const auto it = g_blocked.find(tried); it != g_blocked.end()) {
            const auto text = std::format("{} is using this", it->second.empty() ? "Another player" : it->second);
            RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
            LOG_I(Sync, "furniture: we tried {:08X}, which {} is using", tried, it->second);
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
            it = g_stale.erase(it);
            changed = true;
        }
        // References that never turn up (another save, a removed mod): forgotten after a minute.
        if (++g_staleTries >= 30 && !g_stale.empty()) {
            LOG_I(Sync, "furniture: {} old blocks not found in this game; forgotten", g_stale.size());
            g_stale.clear();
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
