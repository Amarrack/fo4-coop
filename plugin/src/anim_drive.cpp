#include "anim_drive.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <format>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "anim_spy.h"
#include "diag.h"
#include "rtti_peek.h"

#include <windows.h>

namespace wp::plugin::anim_drive {
namespace {

using Holder = RE::IAnimationGraphManagerHolder;
using GraphMgr = RE::BSTSmartPointer<RE::BSAnimationGraphManager>;

constexpr std::size_t kNotify = 0x01;      // NotifyAnimationGraphImpl
constexpr std::size_t kPreUpdate = 0x16;   // PreUpdateAnimationGraphManager
constexpr std::size_t kPostUpdate = 0x17;  // PostUpdateAnimationGraphManager
constexpr std::size_t kSlots = 96;    // stand-ins plus a guest's copies of the host's NPCs

struct Values {
    std::array<float, kMaxAnimFloats> floats{};
    int           count = 0;
    std::uint32_t bools = 0;
};

constexpr std::size_t kMaxTables = 32;     // distinct channel classes we can hook
constexpr std::size_t kMaxInstances = 48;  // channel objects tracked per stand-in

struct Slot {
    std::atomic<const Holder*> holder{nullptr};  // key; null = free
    std::atomic<const RE::Actor*> actor{nullptr};  // the same stand-in, as the channels see it
    std::array<std::atomic<bool>, kMaxTables> channelLogged{};  // per hooked channel class
    std::atomic<std::uint64_t> channelWrites{0};
    std::atomic<std::uint64_t> postUpdates{0};
    std::atomic<int>           channels{-1};     // channels on its graph that we drive; -1 = not looked yet
    // The channel objects on this stand-in's graph, refreshed before each of its graph
    // updates. A polled channel is ours when it is in this list.
    std::array<std::atomic<const void*>, kMaxInstances> instances{};
    std::atomic<int>           instanceCount{0};
    std::atomic<bool>          scanListLogged{false}, scanProblemLogged{false};
    // What the graph held after one of its recent updates, next to what we wrote
    // before it (twice a second; under g_mtx).
    Values        sent, after;
    std::uint64_t afterFound = 0;      // bit i: value i exists on this graph
    std::uint32_t afterBoolFound = 0;
    bool          haveAfter = false;
    Values                     values;           // under g_mtx
    std::vector<Local>         locals;           // under g_mtx
    std::atomic<int>           wantDrawn{-1};    // its player's weapon: -1 unknown, 0 away, 1 out
    std::atomic<bool>          wantSprint{false};
    std::atomic<int>           wantSneak{-1};    // -1 unknown, 0 standing, 1 sneaking
    std::atomic<bool>          mirror{false};    // a guest's copy of a host NPC: its own game's events are refused
    std::atomic<int>           deathRefused{0};  // a mirror's own 'Ragdoll' (1) / 'RagdollInstant' (2) refused while it still counted as alive
    std::atomic<bool>          combatSeen{false};  // a stand-in's own AI started a fight (see takeCombat)
    std::atomic<std::uint64_t> blockedDraws{0}, blockedEvents{0};
    std::atomic<std::uint64_t> preUpdates{0};
    std::atomic<float>         wrote{0}, readBack{0};
    std::atomic<bool>          readOk{false};
};

std::array<Slot, kSlots> g_slots;
std::mutex               g_mtx;      // values and names
std::vector<Var>         g_floats;   // under g_mtx
std::vector<RE::BSFixedString> g_bools;

using update_t = void (*)(const Holder*, const GraphMgr&);
std::atomic<update_t>       g_origPre{nullptr}, g_origPost{nullptr};
std::atomic<std::uintptr_t> g_hookedVtable{0};

void scanChannels(Slot& slot, const void* managerRef);
void compareAfterUpdate(Slot& slot, const Holder* self);

Slot* find(const Holder* h) {
    for (auto& s : g_slots)
        if (s.holder.load(std::memory_order_acquire) == h) return &s;
    return nullptr;
}

// Every animation event sent to an actor that isn't the player (the player has its own
// table) passes here. Nothing is changed: the event and the graph's answer are recorded
// for stand-ins and for real human NPCs (anim_spy).
using notify_t = bool (*)(Holder*, const RE::BSFixedString&);
std::atomic<notify_t> g_origNotify{nullptr};

std::atomic<bool> g_guard{true};

// The host's NPCs (see the header). Any thread.
std::mutex g_liveMtx;
std::unordered_map<std::uint32_t, std::uint32_t> g_live;    // reference id -> last update, ms (under g_liveMtx)
std::unordered_set<std::uint32_t>                g_tapped;  // under g_liveMtx
std::deque<std::pair<std::uint32_t, std::string>> g_tappedEvents;  // under g_liveMtx
std::atomic<bool>          g_anyTapped{false};
std::atomic<std::uint64_t> g_tapDropped{0};

std::uint32_t nowMs() {
    using namespace std::chrono;
    return static_cast<std::uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void noteLive(const Holder* self) {
    const auto id = static_cast<const RE::Actor*>(self)->GetFormID();
    if (!id) return;
    const auto now = nowMs();
    std::scoped_lock lock(g_liveMtx);
    if (g_live.size() < 512 || g_live.count(id)) g_live[id] = now;
}

void tap(const Holder* self, const RE::BSFixedString& event) {
    if (!g_anyTapped.load(std::memory_order_relaxed)) return;
    const auto id = static_cast<const RE::Actor*>(self)->GetFormID();
    std::scoped_lock lock(g_liveMtx);
    if (!g_tapped.count(id)) return;
    if (g_tappedEvents.size() >= 512) {  // nobody is taking them: don't grow
        g_tapDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_tappedEvents.emplace_back(id, event.c_str());
}

// Does `text` contain `part`, whatever the case?
bool hasPart(const char* text, const char* part) {
    const std::size_t n = std::strlen(part);
    for (; *text; ++text)
        if (_strnicmp(text, part, n) == 0) return true;
    return false;
}

// True for an event the game itself sends a stand-in against what its player is doing.
bool overruled(Slot& slot, const char* event) {
    if (!event || anim_spy::currentOrigin()) return false;
    if (slot.mirror.load(std::memory_order_relaxed)) return true;
    if (!g_guard.load(std::memory_order_relaxed)) return false;
    // A stand-in never fights on its own: its player's attacks arrive as our replays. The
    // game's own "a fight begins" and attack starts for it are its AI's (third Steam test).
    if (_stricmp(event, "combatStateStart") == 0) {
        slot.combatSeen.store(true, std::memory_order_relaxed);
        return true;
    }
    if ((hasPart(event, "attack") && hasPart(event, "start")) || hasPart(event, "bash")) {
        slot.combatSeen.store(true, std::memory_order_relaxed);
        return true;
    }
    if (slot.wantDrawn.load(std::memory_order_relaxed) == 1 &&
        (_stricmp(event, "Unequip") == 0 || _stricmp(event, "weapUnequip") == 0 || _stricmp(event, "weaponSheathe") == 0))
        return true;
    if (slot.wantSprint.load(std::memory_order_relaxed) && _stricmp(event, "SprintStop") == 0) return true;
    const int sneak = slot.wantSneak.load(std::memory_order_relaxed);
    if (sneak == 1 && _stricmp(event, "sneakStop") == 0) return true;
    if (sneak == 0 && _stricmp(event, "sneakStart") == 0) return true;
    return false;
}

bool notifyThunk(Holder* self, const RE::BSFixedString& event) {
    Slot* slot = find(self);
    // A guest's copy of one of the host's actors that dies in the guest's own game (the
    // guest's own kill shot): how it falls is the game's to play. Dec 21 night test: "refused
    // our own game's 'Ragdoll'" on the frame of the guest's kill, so the copy died without
    // its fall. A death animation only ever comes with a death; a ragdoll can also be a
    // knock-down of a living actor, so that one passes once the actor counts as dying, and is
    // otherwise kept for npcs to play when it sees the death (takeRefusedDeath).
    bool deathPass = false;
    if (slot && slot->mirror.load(std::memory_order_relaxed) && !anim_spy::currentOrigin() && isDeathEvent(event.c_str())) {
        const auto life = static_cast<unsigned>(static_cast<const RE::Actor*>(self)->lifeState);
        const bool ragdoll = _strnicmp(event.c_str(), "Ragdoll", 7) == 0;
        if (!ragdoll || life == 1u || life == 2u) deathPass = true;
        else slot->deathRefused.store(_stricmp(event.c_str(), "RagdollInstant") == 0 ? 2 : 1, std::memory_order_relaxed);
    }
    if (slot && !deathPass && overruled(*slot, event.c_str())) {
        if (slot->mirror.load(std::memory_order_relaxed)) {
            if (slot->blockedEvents.fetch_add(1, std::memory_order_relaxed) < 8)
                LOG_D(Sync, "npc {:08X}: refused our own game's '{}' (the host runs this actor); {}",
                      static_cast<const RE::Actor*>(self)->GetFormID(), event.c_str(),
                      anim_spy::actorState(static_cast<const RE::Actor*>(self)));
            return false;
        }
        if (slot->blockedEvents.fetch_add(1, std::memory_order_relaxed) < 12)
            LOG_I(Anim, "stand-in {:08X}: refused the game's own '{}' (its player has the weapon {}, sprinting {}); {}",
                  static_cast<const RE::Actor*>(self)->GetFormID(), event.c_str(),
                  slot->wantDrawn.load() == 1 ? "out" : "away", slot->wantSprint.load(),
                  anim_spy::actorState(static_cast<const RE::Actor*>(self)));
        return false;
    }
    const auto orig = g_origNotify.load();
    const bool taken = orig ? orig(self, event) : false;
    anim_spy::onActorEvent(self, event, taken, slot != nullptr);
    if (taken && !slot) tap(self, event);
    return taken;
}

// The actor's own draw / put-away function (main table, slot 0xC9). The game's AI calls
// it for NPCs; for a stand-in only calls that agree with its player go through.
constexpr std::size_t kDrawWeapon = 0xC9;
using draw_t = void (*)(RE::Actor*, bool);
std::atomic<draw_t> g_origDraw{nullptr};
std::atomic<bool>   g_drawHookTried{false};

void drawThunk(RE::Actor* self, bool draw) {
    if (g_guard.load(std::memory_order_relaxed) && self) {
        if (Slot* slot = find(static_cast<const Holder*>(self))) {
            const int want = slot->wantDrawn.load(std::memory_order_relaxed);
            if (want >= 0 && (want == 1) != draw && !anim_spy::currentOrigin()) {
                if (slot->blockedDraws.fetch_add(1, std::memory_order_relaxed) < 12)
                    LOG_I(Anim, "stand-in {:08X}: refused the game's own {} (its player has the weapon {}); {}",
                          self->GetFormID(), draw ? "weapon draw" : "weapon put-away", want == 1 ? "out" : "away",
                          anim_spy::actorState(self));
                return;
            }
        }
    }
    if (const auto orig = g_origDraw.load()) orig(self, draw);
}

// Once, from the first live stand-in: only when its main table is the Actor table the
// headers name and the slot holds a function of the game.
void hookDraw(RE::Actor* actor) {
    if (g_drawHookTried.exchange(true)) return;
    auto** vtbl = *reinterpret_cast<std::uintptr_t***>(actor);
    const auto address = reinterpret_cast<std::uintptr_t>(vtbl);
    const REL::Relocation<std::uintptr_t> expected{RE::VTABLE::Actor[0]};
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    char cls[96] = "?";
    std::uint32_t offset = 0xFFFFFFFFu;
    const bool named = rtti::className(address, cls, sizeof(cls), &offset);
    const auto was = reinterpret_cast<std::uintptr_t>(vtbl[kDrawWeapon]);
    LOG_I(Anim, "stand-in main table: Fallout4.exe+{:X} (Actor table expected +{:X}), class '{}' offset {}, draw slot "
                "holds +{:X}",
          address - base, expected.address() - base, named ? cls : "unreadable", offset, was - base);
    if (address != expected.address() || !named || offset != 0 || !rtti::inGameImage(was)) {
        LOG_W(Anim, "not guarding the stand-in's weapon draw: its main table is not the one expected");
        return;
    }
    g_origDraw = reinterpret_cast<draw_t>(vtbl[kDrawWeapon]);
    const auto mine = reinterpret_cast<std::uintptr_t>(&drawThunk);
    if (REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kDrawWeapon]), &mine, sizeof(mine)))
        LOG_I(Anim, "weapon draw guard on for stand-ins");
    else LOG_W(Anim, "could not install the weapon draw guard");
}

void preThunk(const Holder* self, const GraphMgr& mgr) {
    if (const auto orig = g_origPre.load()) orig(self, mgr);
    Slot* slot = find(self);
    if (!slot) return;  // not a stand-in: the usual case, no lock taken
    // Which channel objects are this stand-in's, as of this update (the polls follow).
    scanChannels(*slot, &mgr);
    Values v;
    std::vector<Var> floats;
    std::vector<RE::BSFixedString> bools;
    std::vector<Local> locals;
    {
        std::scoped_lock lock(g_mtx);
        if (slot->holder.load() != self) return;
        v = slot->values;
        floats = g_floats;
        bools = g_bools;
        locals = slot->locals;
    }
    auto* holder = const_cast<Holder*>(self);
    for (const auto& l : locals) holder->SetGraphVariableInt(l.name, l.value);
    const auto n = std::min<std::size_t>(static_cast<std::size_t>(v.count), floats.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (floats[i].isInt) holder->SetGraphVariableInt(floats[i].name, static_cast<int>(std::lround(v.floats[i])));
        else holder->SetGraphVariableFloat(floats[i].name, v.floats[i]);
    }
    for (std::size_t i = 0; i < bools.size(); ++i) holder->SetGraphVariableBool(bools[i], (v.bools >> i) & 1u);
    if (n > 0) slot->wrote.store(v.floats[0]);
    slot->preUpdates.fetch_add(1, std::memory_order_relaxed);
}

// Reads every copied value back after a graph update and keeps it next to what was
// written before that update: the status line then names the values this stand-in's
// graph lacks, and the ones it changed (computed by the graph itself or by the engine).
void compareAfterUpdate(Slot& slot, const Holder* self) {
    Values sent;
    std::vector<Var> floats;
    std::vector<RE::BSFixedString> bools;
    {
        std::scoped_lock lock(g_mtx);
        sent = slot.values;
        floats = g_floats;
        bools = g_bools;
    }
    Values after;
    std::uint64_t found = 0;
    std::uint32_t boolFound = 0;
    const auto n = std::min<std::size_t>(static_cast<std::size_t>((std::max)(sent.count, 0)), floats.size());
    after.count = static_cast<int>(n);
    for (std::size_t i = 0; i < n; ++i) {
        float f = 0;
        std::int32_t whole = 0;
        const bool ok = floats[i].isInt ? self->GetGraphVariableImplInt(floats[i].name, whole)
                                        : self->GetGraphVariableImplFloat(floats[i].name, f);
        after.floats[i] = floats[i].isInt ? static_cast<float>(whole) : f;
        if (ok) found |= std::uint64_t{1} << i;
    }
    for (std::size_t i = 0; i < bools.size() && i < 32; ++i) {
        bool b = false;
        if (self->GetGraphVariableImplBool(bools[i], b)) boolFound |= std::uint32_t{1} << i;
        if (b) after.bools |= std::uint32_t{1} << i;
    }
    std::scoped_lock lock(g_mtx);
    slot.sent = sent;
    slot.after = after;
    slot.afterFound = found;
    slot.afterBoolFound = boolFound;
    slot.haveAfter = true;
}

// Left-over stand-ins. A stand-in is a reference the game saves like any other, so a save
// made during a session (the exit save on quitting, a quicksave) brings it back on the
// next load: a copy of a player that nobody drives, standing where it was (retests 11
// and 12). Every actor's graph update passes here, so one that was placed from a
// stand-in record and that we are not driving is noted for the game thread to remove.
constexpr std::size_t kMaxBases = 16;
std::array<std::atomic<std::uint32_t>, kMaxBases> g_standInBases{};
std::atomic<int>           g_standInBaseCount{0};
std::mutex                 g_strayMtx;
std::vector<std::uint32_t> g_strays;  // under g_strayMtx

bool isStandInBase(std::uint32_t id) {
    const int n = g_standInBaseCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_standInBases[static_cast<std::size_t>(i)].load(std::memory_order_relaxed) == id) return true;
    return false;
}

void noteStray(const Holder* self) {
    if (g_standInBaseCount.load(std::memory_order_relaxed) == 0) return;
    auto* actor = const_cast<RE::Actor*>(static_cast<const RE::Actor*>(self));
    const auto id = actor->GetFormID();
    if (id < 0xFF000000u) return;  // stand-ins are placed while playing; a plugin's own actors never are ours
    if (!standInBaseOf(actor)) return;
    std::scoped_lock lock(g_strayMtx);
    if (g_strays.size() < 32 && std::find(g_strays.begin(), g_strays.end(), id) == g_strays.end()) g_strays.push_back(id);
}

void postThunk(const Holder* self, const GraphMgr& mgr) {
    if (const auto orig = g_origPost.load()) orig(self, mgr);
    Slot* slot = find(self);
    anim_spy::sample(self, slot != nullptr);
    if (!slot) {
        noteStray(self);
        noteLive(self);
        return;
    }
    const auto update = slot->postUpdates.fetch_add(1, std::memory_order_relaxed) + 1;
    if (update % 30 == 0) compareAfterUpdate(*slot, self);
    RE::BSFixedString first;
    bool isInt = false;
    {
        std::scoped_lock lock(g_mtx);
        if (g_floats.empty()) return;
        first = g_floats[0].name;
        isInt = g_floats[0].isInt;
    }
    float f = 0;
    std::int32_t i = 0;
    const bool ok = isInt ? self->GetGraphVariableImplInt(first, i) : self->GetGraphVariableImplFloat(first, f);
    slot->readBack.store(isInt ? static_cast<float>(i) : f);
    slot->readOk.store(ok);
}

// ---------------------------------------------------------------------------------------
// Channels. Retest 6: Speed written before the graph update was 0 again after it. The
// engine feeds values such as Speed, Direction and TurnDelta through "channels": small
// objects that ask the actor for the value during every graph update and overwrite the
// variable. A stand-in placed by us isn't moving as far as the engine knows, so its
// Speed channel says 0 and the run never shows. We hook the channels' poll function and,
// for stand-ins only, replace the polled value with the one their player sent.
//
// Nothing here trusts header ids. The channels are found on a live stand-in's own graph
// manager and each class is named by the game's type information:
//   graph manager: +0x10 and +0x28 arrays of channel pointers (data, capacity, count)
//   channel:       +0x10 variable name, +0x18 value; vfunc 1 = poll
// Every read of game memory in the scan is guarded: a wrong guess ends the scan.
//
// Retest 7 confirmed that layout (12 channels listed with the right names and values)
// and showed that only some classes keep their actor at +0x20: Speed, Direction and
// TurnDelta don't, so their polls were never recognised as a stand-in's. A polled
// channel is now recognised by being one of the objects on a stand-in's own graph,
// which the scan lists again before every update of that graph.

constexpr int kMaxScan = 96;  // channels looked at on one graph manager

enum class ChanType : std::uint8_t { Float, Int, Bool, Other };

constexpr const char* typeName(ChanType t) {
    switch (t) {
        case ChanType::Float: return "float";
        case ChanType::Int: return "int";
        case ChanType::Bool: return "bool";
        default: return "other";
    }
}

using poll_t = std::uintptr_t (*)(void*, std::uintptr_t, std::uintptr_t, std::uintptr_t);

struct Table {
    std::atomic<std::uintptr_t> vtable{0};
    std::atomic<poll_t>         orig{nullptr};
    ChanType                    type = ChanType::Other;
    char                        cls[48]{};
    const char*                 fallbackVar = nullptr;  // when the channel's own name isn't in our lists
};
std::array<Table, kMaxTables> g_tables;      // filled in order; an entry never changes once hooked
std::atomic<std::size_t>      g_tableCount{0};   // written under g_chanMtx
std::mutex                    g_chanMtx;
std::atomic<int>              g_driven{0};   // stand-ins with a slot

// Copies the channel's variable name out; a bad pointer ends the read instead of the game.
bool channelName(const void* channel, char* out, std::size_t size) {
    __try {
        const auto* name = reinterpret_cast<const RE::BSFixedString*>(static_cast<const char*>(channel) + 0x10);
        const char* text = name->c_str();
        if (!text) return false;
        std::size_t i = 0;
        for (; i + 1 < size && text[i]; ++i) out[i] = text[i];
        out[i] = 0;
        return i > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
        return false;
    }
}

void onChannel(std::size_t k, void* channel) {
    if (g_driven.load(std::memory_order_relaxed) <= 0) return;
    Slot* slot = nullptr;
    for (auto& s : g_slots) {
        if (!s.holder.load(std::memory_order_acquire)) continue;
        const auto n = static_cast<std::size_t>(std::clamp(s.instanceCount.load(std::memory_order_acquire), 0,
                                                           static_cast<int>(kMaxInstances)));
        for (std::size_t i = 0; i < n && !slot; ++i)
            if (s.instances[i].load(std::memory_order_relaxed) == channel) slot = &s;
        if (slot) break;
    }
    if (!slot) return;  // some other actor's channel: untouched
    const auto* owner = slot->actor.load(std::memory_order_acquire);
    if (!owner) return;

    const Table& table = g_tables[k];
    char name[64];
    if (!channelName(channel, name, sizeof(name))) name[0] = 0;

    enum class Have { NotOurs, NoValueYet, Value } have = Have::NotOurs;
    float ours = 0;
    {
        std::scoped_lock lock(g_mtx);
        const auto count = static_cast<std::size_t>((std::max)(slot->values.count, 0));
        std::size_t index = g_floats.size();
        for (std::size_t i = 0; i < g_floats.size() && name[0]; ++i)
            if (_stricmp(g_floats[i].name.c_str(), name) == 0) index = i;
        std::size_t flag = g_bools.size();
        if (index == g_floats.size())
            for (std::size_t i = 0; i < g_bools.size() && name[0]; ++i)
                if (_stricmp(g_bools[i].c_str(), name) == 0) flag = i;
        if (index == g_floats.size() && flag == g_bools.size() && table.fallbackVar)
            for (std::size_t i = 0; i < g_floats.size(); ++i)
                if (_stricmp(g_floats[i].name.c_str(), table.fallbackVar) == 0) index = i;
        if (index < g_floats.size()) {
            have = index < count ? Have::Value : Have::NoValueYet;
            if (have == Have::Value) ours = slot->values.floats[index];
        } else if (flag < g_bools.size()) {
            have = count > 0 ? Have::Value : Have::NoValueYet;
            ours = ((slot->values.bools >> flag) & 1u) ? 1.f : 0.f;
        }
    }

    char* raw = static_cast<char*>(channel) + 0x18;
    const bool  isFloat = table.type == ChanType::Float;
    const float engine = isFloat ? *reinterpret_cast<const float*>(raw)
                                 : static_cast<float>(*reinterpret_cast<const std::int32_t*>(raw));
    if (have == Have::Value) {
        if (isFloat) *reinterpret_cast<float*>(raw) = ours;
        else *reinterpret_cast<std::int32_t*>(raw) = static_cast<std::int32_t>(std::lround(ours));
        slot->channelWrites.fetch_add(1, std::memory_order_relaxed);
    }
    if (!slot->channelLogged[k].exchange(true))
        LOG_I(Anim, "channel {} ({}) feeds '{}' on stand-in {:08X}: the game says {:.1f}, {}",
              static_cast<const char*>(table.cls), typeName(table.type), static_cast<const char*>(name),
              owner->GetFormID(), engine,
              have == Have::Value ? std::format("we put {:.1f}", ours)
                                  : std::string(have == Have::NoValueYet ? "no value from its player yet"
                                                                         : "left alone (not in anim_floats or anim_bools)"));
}

template <std::size_t K>
std::uintptr_t pollThunk(void* self, std::uintptr_t a2, std::uintptr_t a3, std::uintptr_t a4) {
    const auto orig = g_tables[K].orig.load(std::memory_order_acquire);
    const auto result = orig ? orig(self, a2, a3, a4) : 0;
    onChannel(K, self);
    return result;
}

template <std::size_t... I>
constexpr std::array<poll_t, sizeof...(I)> makeThunks(std::index_sequence<I...>) {
    return {&pollThunk<I>...};
}
constexpr auto kThunks = makeThunks(std::make_index_sequence<kMaxTables>{});

struct ChannelInfo {
    void*          channel = nullptr;
    std::uintptr_t vtable = 0;
    std::uintptr_t poll = 0;
    std::uint32_t  raw = 0;
    char           var[64]{};
};

// Reads the channel lists of the graph manager behind `managerRef` (the smart pointer
// the update hooks receive). Returns how many channels were read, 0 for none, -1 when
// the memory wasn't what we expected. `managerVtable` gets the manager's vtable.
int readChannels(const void* managerRef, ChannelInfo* out, int max, std::uint32_t* counts,
                 std::uintptr_t* managerVtable) {
    int n = 0;
    __try {
        const char* manager = *reinterpret_cast<const char* const*>(managerRef);
        if (!manager) return 0;
        *managerVtable = *reinterpret_cast<const std::uintptr_t*>(manager);
        if (!rtti::inGameImage(*managerVtable)) return -1;
        for (int list = 0; list < 2; ++list) {
            const char* arr = manager + (list == 0 ? 0x10 : 0x28);
            void* const* data = *reinterpret_cast<void* const* const*>(arr);
            const std::uint32_t size = *reinterpret_cast<const std::uint32_t*>(arr + 0x10);
            counts[list] = size;
            if (!data || size > 256) continue;
            for (std::uint32_t i = 0; i < size && n < max; ++i) {
                void* ch = data[i];
                if (!ch) continue;
                bool seen = false;
                for (int j = 0; j < n; ++j) seen = seen || out[j].channel == ch;
                if (seen) continue;
                const auto vtable = *reinterpret_cast<const std::uintptr_t*>(ch);
                if ((vtable & 7) != 0 || !rtti::inGameImage(vtable)) continue;
                ChannelInfo& c = out[n];
                c.channel = ch;
                c.vtable = vtable;
                c.poll = reinterpret_cast<const std::uintptr_t*>(vtable)[1];
                c.raw = *reinterpret_cast<const std::uint32_t*>(static_cast<const char*>(ch) + 0x18);
                c.var[0] = 0;
                const char* text =
                    reinterpret_cast<const RE::BSFixedString*>(static_cast<const char*>(ch) + 0x10)->c_str();
                if (text) {
                    std::size_t k = 0;
                    for (; k + 1 < sizeof(c.var) && text[k]; ++k) c.var[k] = text[k];
                    c.var[k] = 0;
                }
                ++n;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return n;
}

// ".?AV?$BSTAnimationGraphDataChannel@VActor@@MVActorSpeedChannel@@@@" gives
// "ActorSpeedChannel", float. False for anything that isn't a channel of an Actor.
bool parseChannelClass(const char* decorated, char* cls, std::size_t size, ChanType& type) {
    static constexpr char kMarker[] = "BSTAnimationGraphDataChannel@VActor@@";
    const char* p = std::strstr(decorated, kMarker);
    if (!p) return false;
    p += sizeof(kMarker) - 1;
    if (*p == 'M') type = ChanType::Float;
    else if (*p == 'H') type = ChanType::Int;
    else if (p[0] == '_' && p[1] == 'N') type = ChanType::Bool;
    else type = ChanType::Other;
    while (*p && *p != 'V' && *p != 'U') ++p;  // past the value type, to the channel class
    if (!*p) return false;
    ++p;
    if (p[0] == '?' && p[1] == '$') p += 2;    // the class is itself a template
    std::size_t i = 0;
    for (; i + 1 < size && p[i] && p[i] != '@'; ++i) cls[i] = p[i];
    cls[i] = 0;
    return i > 0;
}

const char* fallbackFor(const char* cls) {
    static constexpr std::array<std::pair<const char*, const char*>, 5> kMap{{
        {"ActorSpeedChannel", "Speed"},
        {"ActorSpeedSmoothedChannel", "Speed"},
        {"ActorDirectionChannel", "Direction"},
        {"ActorTurnDeltaChannel", "TurnDelta"},
        {"ActorTurnDeltaSmoothedChannel", "TurnDelta"},
    }};
    for (const auto& [name, var] : kMap)
        if (std::strcmp(cls, name) == 0) return var;
    return nullptr;
}

// The table index of a hooked channel class, -1 when it isn't hooked.
int tableOf(std::uintptr_t vtable) {
    const auto n = g_tableCount.load(std::memory_order_acquire);
    for (std::size_t i = 0; i < n; ++i)
        if (g_tables[i].vtable.load(std::memory_order_relaxed) == vtable) return static_cast<int>(i);
    return -1;
}

// Hooks one channel class (once). Returns its table index, -1 when it couldn't be hooked.
int hookTable(const ChannelInfo& c, const char* cls, ChanType type) {
    std::scoped_lock lock(g_chanMtx);
    if (const int known = tableOf(c.vtable); known >= 0) return known;
    const std::size_t k = g_tableCount.load();
    if (k == kMaxTables) {
        static bool said = false;
        if (!said) LOG_W(Anim, "more than {} channel classes; '{}' and later ones aren't driven", kMaxTables, cls);
        said = true;
        return -1;
    }
    // The poll function must be the game's own: this also stops a second hook on a
    // table we already patched.
    if (!rtti::inGameImage(c.poll)) {
        LOG_W(Anim, "channel class {}: its poll function isn't inside Fallout4.exe; left alone", cls);
        return -1;
    }
    Table& t = g_tables[k];
    t.type = type;
    std::snprintf(t.cls, sizeof(t.cls), "%s", cls);
    t.fallbackVar = type == ChanType::Float ? fallbackFor(cls) : nullptr;
    t.orig.store(reinterpret_cast<poll_t>(c.poll), std::memory_order_release);
    const auto thunk = reinterpret_cast<std::uintptr_t>(kThunks[k]);
    auto* vtbl = reinterpret_cast<std::uintptr_t*>(c.vtable);
    if (!REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[1]), &thunk, sizeof(thunk))) {
        LOG_E(Anim, "channel class {}: could not write the hook", cls);
        t.orig.store(nullptr);
        return -1;
    }
    t.vtable.store(c.vtable);
    g_tableCount.store(k + 1, std::memory_order_release);
    const auto base = rtti::imageBase();
    LOG_I(Anim, "channel class {} ({}) hooked: table Fallout4.exe+{:X}, poll was +{:X}", cls, typeName(type),
          c.vtable - base, c.poll - base);
    return static_cast<int>(k);
}

// Lists the channel objects on this stand-in's graph, hooks any class not hooked yet,
// and records the objects so their polls are recognised. Runs from the graph update
// hook before every update of a stand-in's graph: graphs load late, drawing a weapon
// can bring new channels, and a list that is one update old is never stale.
void scanChannels(Slot& slot, const void* managerRef) {
    const auto* actor = slot.actor.load(std::memory_order_acquire);
    if (!actor || !managerRef) return;
    std::array<ChannelInfo, kMaxScan> found;
    std::uint32_t  counts[2]{};
    std::uintptr_t managerVtable = 0;
    const int n = readChannels(managerRef, found.data(), kMaxScan, counts, &managerVtable);
    if (n <= 0) {
        slot.instanceCount.store(0, std::memory_order_release);
        // Normal for the first updates (no graph yet); say so once if it stays that way.
        if (slot.preUpdates.load(std::memory_order_relaxed) > 300 && !slot.scanProblemLogged.exchange(true)) {
            char managerClass[96];
            const bool named = managerVtable != 0 && rtti::className(managerVtable, managerClass, sizeof(managerClass));
            LOG_W(Anim, "stand-in {:08X}: no animation channels read (result {}, lists {} and {}, graph manager class "
                        "'{}'); run and sprint speeds can't be forced",
                  actor->GetFormID(), n, counts[0], counts[1], named ? managerClass : "unreadable");
        }
        return;
    }
    const bool list = !slot.scanListLogged.exchange(true);
    if (list) {
        char managerClass[96];
        const bool named = rtti::className(managerVtable, managerClass, sizeof(managerClass));
        LOG_I(Anim, "stand-in {:08X}: {} animation channels on its graph ({} bound, {} bumped), graph manager class '{}'",
              actor->GetFormID(), n, counts[0], counts[1], named ? managerClass : "unreadable");
    }
    std::size_t driven = 0;
    for (int i = 0; i < n; ++i) {
        const ChannelInfo& c = found[static_cast<std::size_t>(i)];
        int table = tableOf(c.vtable);
        char decorated[160];
        char cls[48] = "?";
        ChanType type = ChanType::Other;
        bool haveName = false, actorChannel = false;
        if (table < 0 || list) {  // a class we haven't met, or the one-time listing
            haveName = rtti::className(c.vtable, decorated, sizeof(decorated));
            actorChannel = haveName && parseChannelClass(decorated, cls, sizeof(cls), type);
            if (table < 0 && actorChannel && type != ChanType::Other) table = hookTable(c, cls, type);
        }
        if (table >= 0 && driven < kMaxInstances) slot.instances[driven++].store(c.channel, std::memory_order_relaxed);
        if (list) {
            float value = 0;
            std::memcpy(&value, &c.raw, sizeof(value));
            LOG_I(Anim, "  channel {}: {} ({}) variable '{}', value {} / {:.2f}, {}", i,
                  actorChannel ? cls : (haveName ? decorated : "unnamed class"), typeName(type),
                  static_cast<const char*>(c.var), static_cast<std::int32_t>(c.raw), value,
                  table >= 0 ? "goes through our hook" : "left alone");
        }
    }
    slot.instanceCount.store(static_cast<int>(driven), std::memory_order_release);
    slot.channels.store(static_cast<int>(driven));
    if (list)
        LOG_I(Anim, "stand-in {:08X}: {} of its {} channels go through our hook", actor->GetFormID(), driven, n);
}

// Hooks the graph-holder vtable, once. `vtbl` is read from a live stand-in, or (before
// any stand-in exists) taken from the headers and checked against the game's own type
// information.
bool hookTable(std::uintptr_t** vtbl, const char* whose) {
    const auto address = reinterpret_cast<std::uintptr_t>(vtbl);
    if (const auto done = g_hookedVtable.load()) {
        if (done != address)
            LOG_W(Anim, "a stand-in uses another graph-holder vtable ({:X}, hooked {:X}); it won't be animated", address,
                  done);
        return done == address;
    }
    const REL::Relocation<std::uintptr_t> expected{RE::VTABLE::Actor[5]};
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    LOG_I(Anim, "graph-holder vtable of {}: Fallout4.exe+{:X} (the Actor table we expected: +{:X}, {})", whose,
          address - base, expected.address() - base, address == expected.address() ? "same" : "DIFFERENT");
    if (address != expected.address()) {
        // Not what the headers say: don't patch something we can't identify.
        LOG_E(Anim, "not hooking: the stand-in's graph-holder vtable isn't Actor's; animation copy stays on the old path");
        return false;
    }
    g_origPre = reinterpret_cast<update_t>(vtbl[kPreUpdate]);
    g_origPost = reinterpret_cast<update_t>(vtbl[kPostUpdate]);
    const auto pre = reinterpret_cast<std::uintptr_t>(&preThunk);
    const auto post = reinterpret_cast<std::uintptr_t>(&postThunk);
    if (!REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kPreUpdate]), &pre, sizeof(pre)) ||
        !REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kPostUpdate]), &post, sizeof(post))) {
        LOG_E(Anim, "could not write the animation hooks");
        return false;
    }
    g_hookedVtable = address;
    // The event recorder shares this table. The original must be the game's own.
    if (const auto was = reinterpret_cast<std::uintptr_t>(vtbl[kNotify]); rtti::inGameImage(was)) {
        g_origNotify = reinterpret_cast<notify_t>(vtbl[kNotify]);
        const auto notify = reinterpret_cast<std::uintptr_t>(&notifyThunk);
        if (REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kNotify]), &notify, sizeof(notify)))
            LOG_I(Anim, "animation event recorder on (notify was +{:X})", was - base);
        else LOG_W(Anim, "could not install the animation event recorder");
    }
    LOG_I(Anim, "animation drive hooked (pre-update was +{:X}, post-update +{:X})",
          reinterpret_cast<std::uintptr_t>(g_origPre.load()) - base, reinterpret_cast<std::uintptr_t>(g_origPost.load()) - base);
    return true;
}

bool hook(const Holder* holder) {
    return hookTable(*reinterpret_cast<std::uintptr_t** const*>(holder), "the stand-in");
}

}  // namespace

Var parseVar(const std::string& iniName) {
    Var v;
    if (iniName.rfind("int:", 0) == 0) {
        v.isInt = true;
        v.name = iniName.substr(4).c_str();
    } else {
        v.name = iniName.c_str();
    }
    return v;
}

void configure(std::vector<Var> floats, std::vector<RE::BSFixedString> bools) {
    std::scoped_lock lock(g_mtx);
    g_floats = std::move(floats);
    g_bools = std::move(bools);
}

void drive(RE::Actor* actor, const ActorState& s) {
    if (!actor) return;
    const Holder* holder = static_cast<const Holder*>(actor);
    Slot* slot = find(holder);
    if (!slot) {
        if (!hook(holder)) return;
        std::scoped_lock lock(g_mtx);
        for (auto& candidate : g_slots)
            if (!candidate.holder.load()) {
                candidate.values = {};
                candidate.locals.clear();
                candidate.wantDrawn = -1;
                candidate.wantSprint = false;
                candidate.wantSneak = -1;
                candidate.mirror = false;
                candidate.blockedDraws = 0;
                candidate.blockedEvents = 0;
                candidate.preUpdates = 0;
                candidate.readOk = false;
                candidate.channelWrites = 0;
                candidate.postUpdates = 0;
                candidate.channels = -1;
                candidate.instanceCount = 0;
                candidate.haveAfter = false;
                candidate.scanListLogged = false;
                candidate.scanProblemLogged = false;
                for (auto& c : candidate.channelLogged) c = false;
                candidate.actor.store(actor, std::memory_order_release);
                candidate.holder.store(holder, std::memory_order_release);
                g_driven.fetch_add(1);
                slot = &candidate;
                break;
            }
        if (!slot) return;  // more stand-ins than slots: the rest keep the old path
        LOG_I(Anim, "animation drive on for {:08X}", actor->GetFormID());
        hookDraw(actor);
    }
    std::scoped_lock lock(g_mtx);
    slot->values.count = std::min<int>(s.animCount, kMaxAnimFloats);
    slot->values.floats = s.anim;
    slot->values.bools = s.animBools;
}

void setLocals(RE::Actor* actor, std::vector<Local> locals) {
    if (!actor) return;
    std::scoped_lock lock(g_mtx);
    if (Slot* slot = find(static_cast<const Holder*>(actor))) slot->locals = std::move(locals);
}

void setStandInBases(const std::vector<std::uint32_t>& baseIds) {
    const auto n = (std::min)(baseIds.size(), kMaxBases);
    g_standInBaseCount.store(0, std::memory_order_release);
    for (std::size_t i = 0; i < n; ++i) g_standInBases[i].store(baseIds[i], std::memory_order_relaxed);
    g_standInBaseCount.store(static_cast<int>(n), std::memory_order_release);
}

std::uint32_t standInBaseOf(RE::Actor* actor) {
    if (!actor) return 0;
    // Its own record, or (should the game have made the actor a private copy of a
    // templated record) the record that copy was made from.
    const RE::TESNPC* npc = actor->GetNPC();
    for (int depth = 0; npc && depth < 4; ++depth) {
        if (isStandInBase(npc->GetFormID())) return npc->GetFormID();
        if (npc->faceNPC && isStandInBase(npc->faceNPC->GetFormID())) return npc->faceNPC->GetFormID();
        if (npc->GetFormID() < 0xFF000000u) break;  // a plugin's record that isn't ours
        auto* tmpl = npc->baseTemplateForm;
        npc = tmpl ? tmpl->As<RE::TESNPC>() : nullptr;
    }
    return 0;
}

std::vector<std::uint32_t> takeStrays() {
    std::scoped_lock lock(g_strayMtx);
    return std::exchange(g_strays, {});
}

bool hookEarly() {
    if (g_hookedVtable.load()) return true;
    static bool tried = false;
    if (tried) return false;
    tried = true;
    const REL::Relocation<std::uintptr_t> expected{RE::VTABLE::Actor[5]};
    const auto address = expected.address();
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    // No live stand-in to read the table from yet: ask the game's type information
    // whether this address really is the graph-holder part of Actor before patching it.
    char cls[96] = "?";
    std::uint32_t offset = 0xFFFFFFFFu;
    const bool named = rtti::inGameImage(address) && rtti::className(address, cls, sizeof(cls), &offset);
    auto** vtbl = reinterpret_cast<std::uintptr_t**>(address);
    const bool slotsOk = named && rtti::inGameImage(reinterpret_cast<std::uintptr_t>(vtbl[kPreUpdate])) &&
                         rtti::inGameImage(reinterpret_cast<std::uintptr_t>(vtbl[kPostUpdate]));
    if (!named || std::strcmp(cls, ".?AVActor@@") != 0 || offset != 0x48 || !slotsOk) {
        LOG_W(Anim, "left-over stand-ins are only looked for once a session has a stand-in: the Actor graph table at "
                    "+{:X} reads as class '{}' offset {} (wanted .?AVActor@@ at 72)",
              address - base, named ? cls : "unreadable", offset);
        return false;
    }
    return hookTable(vtbl, "Actor (hooked at load, to find left-over stand-ins)");
}

std::vector<std::uint32_t> liveActors(std::uint32_t maxAgeMs) {
    const auto now = nowMs();
    std::vector<std::uint32_t> out;
    std::scoped_lock lock(g_liveMtx);
    for (auto it = g_live.begin(); it != g_live.end();) {
        const auto age = now - it->second;
        if (age <= maxAgeMs) out.push_back(it->first);
        it = age > 10000 ? g_live.erase(it) : std::next(it);
    }
    return out;
}

void setTapped(const std::vector<std::uint32_t>& refIds) {
    std::scoped_lock lock(g_liveMtx);
    g_tapped.clear();
    g_tapped.insert(refIds.begin(), refIds.end());
    if (g_tapped.empty()) g_tappedEvents.clear();
    g_anyTapped.store(!g_tapped.empty(), std::memory_order_relaxed);
}

std::vector<std::pair<std::uint32_t, std::string>> takeTapped() {
    std::vector<std::pair<std::uint32_t, std::string>> out;
    std::scoped_lock lock(g_liveMtx);
    out.assign(g_tappedEvents.begin(), g_tappedEvents.end());
    g_tappedEvents.clear();
    return out;
}

void setMirror(RE::Actor* actor, bool on) {
    if (!actor) return;
    if (Slot* slot = find(static_cast<const Holder*>(actor))) slot->mirror.store(on, std::memory_order_relaxed);
}

bool isDeathEvent(const char* event) {
    return event && (_stricmp(event, "Ragdoll") == 0 || _stricmp(event, "RagdollInstant") == 0 ||
                     _strnicmp(event, "DeathAnim", 9) == 0);
}

const char* takeRefusedDeath(RE::Actor* actor) {
    Slot* slot = actor ? find(static_cast<const Holder*>(actor)) : nullptr;
    const int which = slot ? slot->deathRefused.exchange(0, std::memory_order_relaxed) : 0;
    return which == 2 ? "RagdollInstant" : which == 1 ? "Ragdoll" : nullptr;
}

void configureGuard(bool on) { g_guard = on; }

bool takeCombat(RE::Actor* actor) {
    Slot* slot = actor ? find(static_cast<const Holder*>(actor)) : nullptr;
    return slot && slot->combatSeen.exchange(false, std::memory_order_relaxed);
}

void setWants(RE::Actor* actor, bool weaponDrawn, bool sprinting, bool sneaking) {
    if (!actor) return;
    if (Slot* slot = find(static_cast<const Holder*>(actor))) {
        slot->wantDrawn.store(weaponDrawn ? 1 : 0, std::memory_order_relaxed);
        slot->wantSprint.store(sprinting, std::memory_order_relaxed);
        slot->wantSneak.store(sneaking ? 1 : 0, std::memory_order_relaxed);
    }
}

void setWeaponWant(RE::Actor* actor, bool weaponDrawn) {
    if (!actor) return;
    if (Slot* slot = find(static_cast<const Holder*>(actor)))
        slot->wantDrawn.store(weaponDrawn ? 1 : 0, std::memory_order_relaxed);
}

void release(RE::Actor* actor) {
    if (!actor) return;
    const Holder* holder = static_cast<const Holder*>(actor);
    std::scoped_lock lock(g_mtx);
    if (Slot* slot = find(holder)) {
        slot->mirror.store(false, std::memory_order_relaxed);
        slot->deathRefused.store(0, std::memory_order_relaxed);
        slot->instanceCount.store(0, std::memory_order_release);
        slot->holder.store(nullptr, std::memory_order_release);
        slot->actor.store(nullptr, std::memory_order_release);
        g_driven.fetch_sub(1);
    }
}

void releaseAll() {
    std::scoped_lock lock(g_mtx);
    for (auto& s : g_slots) {
        s.instanceCount.store(0, std::memory_order_release);
        s.holder.store(nullptr, std::memory_order_release);
        s.actor.store(nullptr, std::memory_order_release);
    }
    g_driven = 0;
}

std::string describe(RE::Actor* actor) {
    if (!actor) return {};
    const Slot* slot = find(static_cast<const Holder*>(actor));
    if (!slot) return "not driven";
    std::scoped_lock lock(g_mtx);
    if (!slot->haveAfter) return "nothing read back yet";
    std::string missing, changed;
    int same = 0;
    const auto n = std::min<std::size_t>(static_cast<std::size_t>((std::max)(slot->after.count, 0)), g_floats.size());
    for (std::size_t i = 0; i < n; ++i) {
        const char* name = g_floats[i].name.c_str();
        if (!((slot->afterFound >> i) & 1u)) {
            missing += std::format("{} ", name);
        } else if (std::abs(slot->sent.floats[i] - slot->after.floats[i]) > (g_floats[i].isInt ? 0.5f : 1.0f)) {
            changed += std::format("{} sent {:.1f} has {:.1f}, ", name, slot->sent.floats[i], slot->after.floats[i]);
        } else {
            ++same;
        }
    }
    for (std::size_t i = 0; i < g_bools.size() && i < 32; ++i) {
        const char* name = g_bools[i].c_str();
        const unsigned sent = (slot->sent.bools >> i) & 1u, has = (slot->after.bools >> i) & 1u;
        if (!((slot->afterBoolFound >> i) & 1u)) missing += std::format("{} ", name);
        else if (sent != has) changed += std::format("{} sent {} has {}, ", name, sent, has);
        else ++same;
    }
    return std::format("{} values kept as sent; changed by the graph: {}; not on this graph: {}", same,
                       changed.empty() ? "none" : changed, missing.empty() ? "none" : missing);
}

Stats stats(RE::Actor* actor) {
    Stats out;
    out.hooked = g_hookedVtable.load() != 0;
    if (!actor) return out;
    if (const Slot* slot = find(static_cast<const Holder*>(actor))) {
        out.preUpdates = slot->preUpdates.load();
        out.wrote = slot->wrote.load();
        out.readBack = slot->readBack.load();
        out.readOk = slot->readOk.load();
        out.channelWrites = slot->channelWrites.load();
        out.channels = slot->channels.load();
        out.blockedDraws = slot->blockedDraws.load();
        out.blockedEvents = slot->blockedEvents.load();
    }
    return out;
}

}  // namespace wp::plugin::anim_drive
