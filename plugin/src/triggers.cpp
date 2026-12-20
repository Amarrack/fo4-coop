#include "triggers.h"
#include "diag.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "crash_log.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::triggers {
namespace {

using clock = std::chrono::steady_clock;

// Where each part sits inside GameScript::BasicEventHandler (CommonLibF4's layout; the
// game's own type information is asked before anything is patched).
constexpr std::uint32_t kEnterPart = 0x198;   // BSTEventSink<TESTriggerEnterEvent>
constexpr std::uint32_t kLeavePart = 0x1A0;   // BSTEventSink<TESTriggerLeaveEvent>
constexpr std::uint32_t kLoadedPart = 0x140;  // BSTEventSink<TESObjectLoadedEvent>: only to learn where the object is
constexpr std::uint32_t kCellPart = 0x090;    // BSTEventSink<TESCellAttachDetachEvent>: the same
constexpr const char*   kClass = ".?AVBasicEventHandler@GameScript@@";
constexpr std::size_t   kProcessEvent = 1;    // BSTEventSink<T>: 0 destructor, 1 ProcessEvent

// Another player this close (meters) means the host's game has the place loaded.
constexpr float kNearMeters = 150.f;
constexpr float kUnitsPerMeter = 70.f;

using process_t = std::int32_t (*)(void* sink, const void* event, void* source);

std::atomic<bool>      g_on{true}, g_installed{false}, g_guest{false};
std::atomic<process_t> g_origEnter{nullptr}, g_origLeave{nullptr}, g_origLoaded{nullptr}, g_origCell{nullptr};
std::atomic<std::uintptr_t> g_handler{0};  // the BasicEventHandler object, once one of its parts was called
std::atomic<void*>          g_enterSource{nullptr};  // the trigger events' source, once one came through

std::mutex           g_mtx;  // g_out, g_debug
std::vector<Entered> g_out;
std::vector<std::string> g_debug;

// Game thread only.
std::unordered_set<std::uint32_t>                    g_held;     // guest: triggers our own game never got (enter held back)
std::unordered_map<std::uint32_t, clock::time_point> g_ranFor;   // host: when a guest's walk-in last ran here
int g_logs = 0, g_heldCount = 0, g_ownCount = 0, g_ranCount = 0;

// The event: two references, the trigger box and the one who walked in. Which one is in
// which place is told by the player: whichever holds our own character.
struct TriggerEvent {
    RE::TESObjectREFR* refs[2];
    std::uint64_t      spare[6];  // room, should the real event be longer than two pointers
};

std::string describe(RE::TESObjectREFR* ref) {
    if (!ref) return "none";
    const auto* base = ref->GetObjectReference();
    std::string name;
    if (base) {
        name = std::string(RE::TESFullName::GetFullName(*base));
        if (name.empty()) {
            if (const char* ed = base->GetFormEditorID(); ed && *ed) name = ed;
        }
    }
    return std::format("{:08X}{}{}", ref->GetFormID(), name.empty() ? "" : " ", name);
}

// Another player's stand-in near our own character: then the host's game has this place
// loaded and can run the trigger box itself.
bool othersNear(RE::PlayerCharacter* player) {
    const auto here = player->GetPosition();
    for (const auto& s : Puppets::get().standIns()) {
        const auto p = s.actor->GetPosition();
        const float dx = p.x - here.x, dy = p.y - here.y, dz = p.z - here.z;
        if (std::sqrt(dx * dx + dy * dy + dz * dz) < kNearMeters * kUnitsPerMeter) return true;
    }
    return false;
}

void publish() {
    std::scoped_lock lock(g_mtx);
    g_debug = {std::format("triggers: {} walk-ins of ours sent to the host, {} run by our own game, {} run here for "
                           "guests",
                           g_heldCount, g_ownCount, g_ranCount)};
}

void noteHandler(void* part, std::uint32_t offset) {
    if (!g_handler.load(std::memory_order_relaxed))
        g_handler = reinterpret_cast<std::uintptr_t>(part) - offset;
}

std::int32_t loadedThunk(void* sink, const void* event, void* source) {
    noteHandler(sink, kLoadedPart);
    return g_origLoaded.load()(sink, event, source);
}
std::int32_t cellThunk(void* sink, const void* event, void* source) {
    noteHandler(sink, kCellPart);
    return g_origCell.load()(sink, event, source);
}

// Which place of the event holds our own character (-1: neither, or both).
int playerSlot(const void* event, RE::TESObjectREFR*& trigger) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    const auto* ev = static_cast<const TriggerEvent*>(event);
    if (!player || !ev) return -1;
    const bool first = ev->refs[0] == player, second = ev->refs[1] == player;
    if (first == second) return -1;
    trigger = ev->refs[first ? 1 : 0];
    return first ? 0 : 1;
}

std::int32_t enterThunk(void* sink, const void* event, void* source) {
    noteHandler(sink, kEnterPart);
    if (source) g_enterSource = source;
    RE::TESObjectREFR* trigger = nullptr;
    const int slot = g_on ? playerSlot(event, trigger) : -1;
    if (slot >= 0 && trigger && g_guest) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (othersNear(player)) {
            g_held.insert(trigger->GetFormID());
            ++g_heldCount;
            {
                std::scoped_lock lock(g_mtx);
                if (g_out.size() < 64) g_out.push_back({trigger->GetFormID(), static_cast<std::uint8_t>(slot)});
            }
            if (g_logs++ < 200)
                LOG_I(Sync, "triggers: we walked into trigger box {}; not run by our own game, sent to the host to run "
                            "(the event holds us in place {})",
                      describe(trigger), slot);
            publish();
            return 0;  // kContinue: our own scripts never hear of it
        }
        ++g_ownCount;
        if (g_logs++ < 200)
            LOG_I(Sync, "triggers: we walked into trigger box {} with nobody else near; our own game runs it (the "
                        "host's game hasn't loaded this place)",
                  describe(trigger));
        publish();
    } else if (slot >= 0 && trigger && g_logs < 200) {
        ++g_logs;
        LOG_D(Sync, "triggers: we walked into trigger box {} (place {}); our own game runs it", describe(trigger), slot);
    }
    return g_origEnter.load()(sink, event, source);
}

std::int32_t leaveThunk(void* sink, const void* event, void* source) {
    RE::TESObjectREFR* trigger = nullptr;
    const int slot = g_on ? playerSlot(event, trigger) : -1;
    // Leaving one our own game never heard us enter: it doesn't hear that either.
    if (slot >= 0 && trigger && g_held.count(trigger->GetFormID())) return 0;
    return g_origLeave.load()(sink, event, source);
}

bool hookPart(std::uint32_t wanted, std::atomic<process_t>& orig, process_t mine, const char* what) {
    const auto base = rtti::imageBase();
    for (const auto& id : RE::VTABLE::GameScript__BasicEventHandler) {
        if (!crash_log::knowsId(id.id())) continue;
        const auto address = id.address();
        if (!rtti::inGameImage(address)) continue;
        char cls[96];
        std::uint32_t offset = 0;
        if (!rtti::className(address, cls, sizeof(cls), &offset) || offset != wanted) continue;
        if (std::strcmp(cls, kClass) != 0) {
            LOG_W(Sync, "triggers: the vtable at +{:X} for {} belongs to '{}', not {}; not hooked", wanted, what, cls,
                  kClass);
            return false;
        }
        auto* vtbl = reinterpret_cast<std::uintptr_t*>(address);
        const auto was = vtbl[kProcessEvent];
        if (!rtti::inGameImage(was)) {
            LOG_W(Sync, "triggers: {}: its ProcessEvent is not the game's own (+{:X}); not hooked", what, was - base);
            return false;
        }
        orig = reinterpret_cast<process_t>(was);
        const auto ptr = reinterpret_cast<std::uintptr_t>(mine);
        if (!REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kProcessEvent]), &ptr, sizeof(ptr))) {
            LOG_W(Sync, "triggers: could not write the {} hook", what);
            return false;
        }
        LOG_I(Sync, "triggers: {} hooked (vtable Fallout4.exe+{:X}, part at +{:X}, ProcessEvent was +{:X})", what,
              address - base, offset, was - base);
        return true;
    }
    LOG_W(Sync, "triggers: no vtable of {} with its part at +{:X} found; {} not hooked", kClass, wanted, what);
    return false;
}

}  // namespace

void configure(const Settings& s) { g_on = s.triggerSync; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "triggers: trigger_sync 0; every game runs its own trigger boxes (ambushes can start twice, or "
                    "for one player only)");
        return;
    }
    // Learning where the object is first, so the host can run a guest's walk-in even
    // before its own character walked into anything.
    hookPart(kLoadedPart, g_origLoaded, &loadedThunk, "object-loaded events");
    hookPart(kCellPart, g_origCell, &cellThunk, "cell attach events");
    const bool enter = hookPart(kEnterPart, g_origEnter, &enterThunk, "trigger-enter events");
    if (enter) hookPart(kLeavePart, g_origLeave, &leaveThunk, "trigger-leave events");
    if (!enter) {
        g_on = false;
        LOG_W(Sync, "triggers: NOT shared: every game runs its own trigger boxes");
    }
}

void setGuest(bool guest) { g_guest = guest; }

std::vector<Entered> take() {
    std::scoped_lock lock(g_mtx);
    std::vector<Entered> out;
    out.swap(g_out);
    return out;
}

void runForGuest(std::uint32_t triggerId, std::uint8_t slot, int player) {
    if (!g_on || slot > 1) return;
    const auto orig = g_origEnter.load();
    const auto handler = g_handler.load();
    auto* form = RE::TESForm::GetFormByID(triggerId);
    auto* trigger = form ? form->As<RE::TESObjectREFR>() : nullptr;
    auto* us = RE::PlayerCharacter::GetSingleton();
    const char* why = nullptr;
    if (!orig) why = "the trigger hook is not in place";
    else if (!handler) why = "the game's event object is not known yet";
    else if (!trigger) why = "no such reference in our game";
    else if (!us || !us->parentCell) why = "our character is not in the world";
    else if (!trigger->parentCell || !trigger->parentCell->IsAttached()) why = "our game hasn't loaded that place";
    if (why) {
        LOG_W(Sync, "triggers: player {} walked into trigger box {:08X}; NOT run here: {}", player, triggerId, why);
        return;
    }
    // Two players walking in at once, or one walking in and out: the box runs once.
    const auto now = clock::now();
    auto& last = g_ranFor[triggerId];
    if (last != clock::time_point{} && now - last < std::chrono::seconds(10)) {
        LOG_D(Sync, "triggers: player {} walked into trigger box {} again; it ran here moments ago", player,
              describe(trigger));
        return;
    }
    last = now;
    TriggerEvent ev{};
    ev.refs[slot] = us;
    ev.refs[1 - slot] = trigger;
    // The source is the one the game's own trigger events came from, if one came through
    // yet; the handler only passes the event on to the trigger's scripts.
    orig(reinterpret_cast<void*>(handler + kEnterPart), &ev, g_enterSource.load());
    ++g_ranCount;
    publish();
    LOG_I(Sync, "triggers: player {} walked into trigger box {}; our game runs it now, as if our own character had "
                "walked in (what it starts is ours, and reaches every guest)",
          player, describe(trigger));
}

void clear() {
    g_guest = false;
    g_held.clear();
    g_ranFor.clear();
    {
        std::scoped_lock lock(g_mtx);
        g_out.clear();
    }
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::triggers
