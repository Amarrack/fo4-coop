#include "triggers.h"
#include "diag.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <memory>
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

std::atomic<bool>      g_on{true}, g_installed{false}, g_guest{false}, g_host{false};
std::atomic<process_t> g_origEnter{nullptr}, g_origLeave{nullptr}, g_origLoaded{nullptr}, g_origCell{nullptr};
std::atomic<std::uintptr_t> g_handler{0};  // the BasicEventHandler object, once one of its parts was called
std::atomic<void*>          g_enterSource{nullptr};  // the trigger events' source, once one came through

std::mutex           g_mtx;  // g_out, g_ran, g_debug
std::vector<Entered> g_out;
std::vector<Ran>     g_ran;  // host: trigger boxes our game ran, for every guest
std::vector<std::string> g_debug;

// Game thread only.
std::unordered_set<std::uint32_t>                    g_held;     // guest: triggers our own game never got (enter held back)
std::unordered_map<std::uint32_t, clock::time_point> g_ranFor;   // host: when a guest's walk-in last ran here
std::unordered_map<std::uint32_t, clock::time_point> g_toldFor;  // host: when we last told the guests about a box
std::unordered_map<std::uint32_t, clock::time_point> g_wokeFor;  // guest: when the host's run of a box last ran here
// Guest: right after our game ran one of the host's boxes, the creatures it wakes play
// their own way out of hiding (out of the ground, out of a wall): our own game's
// animation events are let through for them meanwhile.
clock::time_point g_wakeUntil{};
RE::NiPoint3      g_wakeAt{};
int g_logs = 0, g_heldCount = 0, g_ownCount = 0, g_ranCount = 0, g_wokeCount = 0;

// Random encounters (encounter_sync): which one shows up at a spot is rolled by the game
// (the box's script asks the story manager, which picks one of many at random), so a
// guest's game running such a box gets another encounter than the host's did.
std::atomic<bool> g_encounters{true};
std::mutex        g_encMtx;  // g_encScripts, g_encKnown
std::shared_ptr<const std::vector<std::string>> g_encScripts;
std::unordered_set<std::uint32_t>               g_encKnown;  // boxes found to be random-encounter ones
std::atomic<int> g_encSent{0}, g_encNotRun{0}, g_encLoads{0}, g_encLogs{0}, g_encReleased{0};
// Guest: what each random-encounter box's script was not told so far, and whether the box
// is released: the host's encounter from this box runs in our game too (encounters.h), so
// its script hears everything again (g_encMtx).
struct BoxState {
    bool         attach = false, loaded = false, enter = false, released = false;
    std::uint8_t slot = 1;
};
std::unordered_map<std::uint32_t, BoxState> g_box;
std::atomic<void*> g_loadedSource{nullptr}, g_cellSource{nullptr};

// Guest, any thread: whether the box's script may hear this; if not, what it missed is noted.
enum class Missed { Attach, Loaded, Enter };
bool boxReleasedOrNote(std::uint32_t id, Missed what, std::uint8_t slot = 1) {
    std::scoped_lock lock(g_encMtx);
    auto& b = g_box[id];
    if (b.released) return true;
    if (what == Missed::Attach) b.attach = true;
    else if (what == Missed::Loaded) b.loaded = true;
    else {
        b.enter = true;
        b.slot = slot;
    }
    return false;
}

// A random-encounter box: one of the encounter_scripts (or a script extending one) is
// attached to it. Any thread.
bool encounterBox(RE::TESObjectREFR* ref) {
    if (!g_encounters.load(std::memory_order_relaxed) || !ref) return false;
    const auto id = ref->GetFormID();
    std::shared_ptr<const std::vector<std::string>> names;
    {
        std::scoped_lock lock(g_encMtx);
        if (g_encKnown.count(id)) return true;
        names = g_encScripts;
    }
    if (!names) return false;
    for (const auto& n : *names) {
        if (!hasScript(ref, n.c_str())) continue;
        std::scoped_lock lock(g_encMtx);
        if (g_encKnown.size() < 8192) g_encKnown.insert(id);
        return true;
    }
    return false;
}

// The same, for the events every reference of a loading area gets: only activators are
// looked at more closely (the game's random-encounter boxes are activators).
bool encounterBoxLoading(RE::TESObjectREFR* ref) {
    if (!g_encounters.load(std::memory_order_relaxed) || !ref) return false;
    const auto* base = ref->GetObjectReference();
    return base && base->Is(RE::ENUM_FORM_ID::kACTI) && encounterBox(ref);
}

// Guest: the area with a random-encounter box loads. Its script would roll an encounter of
// our game's own; the host's game rolls for everyone, so the script never hears of it.
void noteEncounterLoadHeld(RE::TESObjectREFR* ref, const char* what) {
    ++g_encLoads;
    if (g_encLogs++ < 200)
        LOG_I(Sync, "encounters: random-encounter box {:08X} {}; its script is not told in our game yet (only the "
                    "host's game rolls random encounters; when it rolls one from this box, ours hears it and runs "
                    "the same one)",
              ref->GetFormID(), what);
}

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
    g_debug = {std::format("triggers: {} walk-ins of ours sent to the host, {} run by our own game alone, {} run here "
                           "for guests, {} of the host's runs run here too",
                           g_heldCount, g_ownCount, g_ranCount, g_wokeCount),
               std::format("encounters: host rolls {}; random-encounter boxes: {} walk-ins of ours sent to the host, {} "
                           "of the host's runs not run here, {} area loads not told to their script, {} boxes released for "
                           "the host's encounter",
                           g_encounters.load() ? "on" : "off", g_encSent.load(), g_encNotRun.load(), g_encLoads.load(),
                           g_encReleased.load())};
}

// Host: every guest's game runs this box too (once per 10 s per box).
void tellGuests(std::uint32_t trigger, int slot, int who) {
    const auto now = clock::now();
    auto& last = g_toldFor[trigger];
    if (last != clock::time_point{} && now - last < std::chrono::seconds(10)) return;
    last = now;
    std::scoped_lock lock(g_mtx);
    if (g_ran.size() < 64) g_ran.push_back({trigger, static_cast<std::uint8_t>(slot), who});
}

void noteHandler(void* part, std::uint32_t offset) {
    if (!g_handler.load(std::memory_order_relaxed))
        g_handler = reinterpret_cast<std::uintptr_t>(part) - offset;
}

std::int32_t loadedThunk(void* sink, const void* event, void* source) {
    noteHandler(sink, kLoadedPart);
    if (source) g_loadedSource = source;
    if (g_on && g_guest && g_encounters && event) {
        const auto* ev = static_cast<const RE::TESObjectLoadedEvent*>(event);
        if (ev->loaded) {
            auto* form = RE::TESForm::GetFormByID(ev->formID);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            if (encounterBoxLoading(ref) && !boxReleasedOrNote(ref->GetFormID(), Missed::Loaded)) {
                noteEncounterLoadHeld(ref, "was loaded");
                return 0;  // kContinue
            }
        }
    }
    return g_origLoaded.load()(sink, event, source);
}
std::int32_t cellThunk(void* sink, const void* event, void* source) {
    noteHandler(sink, kCellPart);
    if (source) g_cellSource = source;
    if (g_on && g_guest && g_encounters && event) {
        const auto* ev = static_cast<const RE::TESCellAttachDetachEvent*>(event);
        auto* ref = ev->isAttaching ? ev->refr.get() : nullptr;
        if (encounterBoxLoading(ref) && !boxReleasedOrNote(ref->GetFormID(), Missed::Attach)) {
            noteEncounterLoadHeld(ref, "came into the loaded area");
            return 0;  // kContinue
        }
    }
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
        // A random-encounter box is never run by a guest's own game, near the others or not:
        // the roll is the host's.
        if (encounterBox(trigger)) {
            const bool released = boxReleasedOrNote(trigger->GetFormID(), Missed::Enter, static_cast<std::uint8_t>(slot));
            ++g_encSent;
            {
                std::scoped_lock lock(g_mtx);
                if (g_out.size() < 64) g_out.push_back({trigger->GetFormID(), static_cast<std::uint8_t>(slot)});
            }
            if (released) {
                // The host's encounter from this box runs in our game too: its script hears us
                // like in any game (only the host's encounter can start, encounters.h).
                if (g_encLogs++ < 200)
                    LOG_I(Sync, "encounters: we walked into random-encounter box {}; the host's encounter from it "
                                "runs here too, so our own game hears it (and the host is told)",
                          describe(trigger));
                return g_origEnter.load()(sink, event, source);
            }
            g_held.insert(trigger->GetFormID());
            ++g_heldCount;
            if (g_encLogs++ < 200)
                LOG_I(Sync, "encounters: we walked into random-encounter box {}; not run by our own game, sent to "
                            "the host: only the host's game rolls which encounter shows up, and everyone gets that one",
                      describe(trigger));
            publish();
            return 0;  // kContinue
        }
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
    } else if (slot >= 0 && trigger) {
        if (g_host) tellGuests(trigger->GetFormID(), slot, 0);
        if (g_logs < 200) {
            ++g_logs;
            LOG_D(Sync, "triggers: we walked into trigger box {} (place {}); our own game runs it{}", describe(trigger),
                  slot, g_host ? ", and the guests' games run it too" : "");
        }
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

void configure(const Settings& s) {
    g_on = s.triggerSync;
    g_encounters = s.encounterSync && !s.encounterScripts.empty();
    auto names = std::make_shared<const std::vector<std::string>>(s.encounterScripts);
    std::scoped_lock lock(g_encMtx);
    g_encScripts = std::move(names);
}

bool encountersHostOnly() { return g_on && g_encounters; }

bool isEncounterBox(RE::TESObjectREFR* ref) { return encounterBox(ref); }

bool releaseEncounterBox(std::uint32_t triggerId, bool force, std::string& said) {
    const auto handler = g_handler.load();
    auto* form = RE::TESForm::GetFormByID(triggerId);
    auto* trigger = form ? form->As<RE::TESObjectREFR>() : nullptr;
    auto* us = RE::PlayerCharacter::GetSingleton();
    const char* why = nullptr;
    if (!g_on || !g_origEnter.load() || !g_origCell.load() || !g_origLoaded.load()) why = "the trigger hooks are not in place";
    else if (!handler) why = "the game's event object is not known yet";
    else if (!trigger) why = "no such reference in our game";
    else if (!us || !us->parentCell) why = "our character is not in the world";
    else if (!trigger->parentCell || !trigger->parentCell->IsAttached()) why = "our game hasn't loaded that place";
    else if (!encounterBox(trigger)) why = "it is not a random-encounter box in our game (no such script on it)";
    if (why) {
        said = why;
        return false;
    }
    BoxState was;
    {
        std::scoped_lock lock(g_encMtx);
        auto& b = g_box[triggerId];
        was = b;
        b = BoxState{};
        b.released = true;
    }
    if (!was.released) ++g_encReleased;
    // What its script missed, in the order a game tells it: loaded, in the loaded area,
    // walked into. `force`: all three, as if the area had just loaded with us in the box.
    const bool loaded = was.loaded || force, attach = was.attach || force, enter = was.enter || force;
    if (loaded) {
        RE::TESObjectLoadedEvent ev{};
        ev.formID = triggerId;
        ev.loaded = true;
        g_origLoaded.load()(reinterpret_cast<void*>(handler + kLoadedPart), &ev, g_loadedSource.load());
    }
    if (attach) {
        RE::TESCellAttachDetachEvent ev{};
        ev.refr = RE::NiPointer<RE::TESObjectREFR>(trigger);
        ev.isAttaching = true;
        g_origCell.load()(reinterpret_cast<void*>(handler + kCellPart), &ev, g_cellSource.load());
    }
    if (enter) {
        g_held.erase(triggerId);
        TriggerEvent ev{};
        const std::uint8_t slot = was.enter ? was.slot : 1;
        ev.refs[slot] = us;
        ev.refs[1 - slot] = trigger;
        g_origEnter.load()(reinterpret_cast<void*>(handler + kEnterPart), &ev, g_enterSource.load());
    }
    said = std::format("its script was told:{}{}{}{}", loaded ? " loaded" : "", attach ? " in the loaded area" : "",
                       enter ? " we walked in" : "", loaded || attach || enter ? "" : " nothing (it had missed nothing)");
    publish();
    return true;
}

void holdEncounterBox(std::uint32_t triggerId) {
    std::scoped_lock lock(g_encMtx);
    if (const auto it = g_box.find(triggerId); it != g_box.end()) it->second = BoxState{};
}
bool guestNow() { return g_guest; }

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
    if (g_on && g_encounters)
        LOG_I(Sync, "encounters: random encounters are rolled by the host's game only (encounter_sync 1): a guest's "
                    "game never runs a random-encounter box itself");
    else
        LOG_I(Sync, "encounters: every game rolls its own random encounters ({}); players can see different ones",
              g_on ? "encounter_sync 0" : "trigger boxes are not shared");
}

void setRole(bool guest, bool host) {
    g_guest = guest;
    g_host = host;
}

std::vector<Ran> takeRan() {
    std::scoped_lock lock(g_mtx);
    std::vector<Ran> out;
    out.swap(g_ran);
    return out;
}

bool waking(const RE::NiPoint3& where) {
    if (g_wakeUntil == clock::time_point{} || clock::now() > g_wakeUntil) return false;
    const float dx = where.x - g_wakeAt.x, dy = where.y - g_wakeAt.y, dz = where.z - g_wakeAt.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz) < 80.f * kUnitsPerMeter;
}

void runForHost(std::uint32_t triggerId, std::uint8_t slot, int who) {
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
        LOG_D(Sync, "triggers: the host's game ran trigger box {:08X}; not here: {}", triggerId, why);
        return;
    }
    if (encounterBox(trigger)) {
        ++g_encNotRun;
        if (g_encLogs++ < 200)
            LOG_I(Sync, "encounters: the host's game ran random-encounter box {} ({}); NOT run here by that alone: our "
                        "game would roll an encounter of its own. The host tells which one it rolled, and ours runs "
                        "that one",
                  describe(trigger), who == 0 ? "the host walked in" : std::format("player {} walked in", who));
        publish();
        return;
    }
    const auto now = clock::now();
    auto& last = g_wokeFor[triggerId];
    if (last != clock::time_point{} && now - last < std::chrono::seconds(10)) return;
    last = now;
    g_held.erase(triggerId);  // our game hears this walk-in now, so it may hear us leave
    g_wakeUntil = now + std::chrono::seconds(5);
    g_wakeAt = trigger->GetPosition();
    TriggerEvent ev{};
    ev.refs[slot] = us;
    ev.refs[1 - slot] = trigger;
    orig(reinterpret_cast<void*>(handler + kEnterPart), &ev, g_enterSource.load());
    ++g_wokeCount;
    publish();
    LOG_I(Sync, "triggers: the host's game ran trigger box {} ({}); ours runs it too, as if our own character had "
                "walked in, so what waits in it wakes here as well (the same actors as the host's)",
          describe(trigger), who == 0 ? "the host walked in" : std::format("player {} walked in", who));
}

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
    tellGuests(triggerId, slot, player);
    publish();
    LOG_I(Sync, "triggers: player {} walked into trigger box {}; our game runs it now, as if our own character had "
                "walked in (what it starts is ours, and reaches every guest)",
          player, describe(trigger));
}

void clear() {
    g_guest = false;
    g_host = false;
    g_held.clear();
    g_ranFor.clear();
    g_toldFor.clear();
    g_wokeFor.clear();
    g_wakeUntil = {};
    {
        std::scoped_lock lock(g_encMtx);
        g_box.clear();
    }
    {
        std::scoped_lock lock(g_mtx);
        g_out.clear();
        g_ran.clear();
    }
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::triggers
