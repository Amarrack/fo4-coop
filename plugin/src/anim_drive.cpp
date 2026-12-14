#include "anim_drive.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <atomic>
#include <mutex>

#include "diag.h"

#include <windows.h>

namespace wp::plugin::anim_drive {
namespace {

using Holder = RE::IAnimationGraphManagerHolder;
using GraphMgr = RE::BSTSmartPointer<RE::BSAnimationGraphManager>;

constexpr std::size_t kPreUpdate = 0x16;   // PreUpdateAnimationGraphManager
constexpr std::size_t kPostUpdate = 0x17;  // PostUpdateAnimationGraphManager
constexpr std::size_t kSlots = 8;

struct Values {
    std::array<float, kMaxAnimFloats> floats{};
    int           count = 0;
    std::uint16_t bools = 0;
};

struct Slot {
    std::atomic<const Holder*> holder{nullptr};  // key; null = free
    Values                     values;           // under g_mtx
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

Slot* find(const Holder* h) {
    for (auto& s : g_slots)
        if (s.holder.load(std::memory_order_acquire) == h) return &s;
    return nullptr;
}

void preThunk(const Holder* self, const GraphMgr& mgr) {
    if (const auto orig = g_origPre.load()) orig(self, mgr);
    Slot* slot = find(self);
    if (!slot) return;  // not a stand-in: the usual case, no lock taken
    Values v;
    std::vector<Var> floats;
    std::vector<RE::BSFixedString> bools;
    {
        std::scoped_lock lock(g_mtx);
        if (slot->holder.load() != self) return;
        v = slot->values;
        floats = g_floats;
        bools = g_bools;
    }
    auto* holder = const_cast<Holder*>(self);
    const auto n = std::min<std::size_t>(static_cast<std::size_t>(v.count), floats.size());
    for (std::size_t i = 0; i < n; ++i) {
        if (floats[i].isInt) holder->SetGraphVariableInt(floats[i].name, static_cast<int>(std::lround(v.floats[i])));
        else holder->SetGraphVariableFloat(floats[i].name, v.floats[i]);
    }
    for (std::size_t i = 0; i < bools.size(); ++i) holder->SetGraphVariableBool(bools[i], (v.bools >> i) & 1u);
    if (n > 0) slot->wrote.store(v.floats[0]);
    slot->preUpdates.fetch_add(1, std::memory_order_relaxed);
}

void postThunk(const Holder* self, const GraphMgr& mgr) {
    if (const auto orig = g_origPost.load()) orig(self, mgr);
    Slot* slot = find(self);
    if (!slot) return;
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

// Hooks the vtable this holder really uses (read from the live object), once.
bool hook(const Holder* holder) {
    auto** vtbl = *reinterpret_cast<std::uintptr_t** const*>(holder);
    const auto address = reinterpret_cast<std::uintptr_t>(vtbl);
    if (const auto done = g_hookedVtable.load()) {
        if (done != address)
            LOG_W(Anim, "a stand-in uses another graph-holder vtable ({:X}, hooked {:X}); it won't be animated", address,
                  done);
        return done == address;
    }
    const REL::Relocation<std::uintptr_t> expected{RE::VTABLE::Actor[5]};
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    LOG_I(Anim, "graph-holder vtable of the stand-in: Fallout4.exe+{:X} (the Actor table we expected: +{:X}, {})",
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
    LOG_I(Anim, "animation drive hooked (pre-update was +{:X}, post-update +{:X})",
          reinterpret_cast<std::uintptr_t>(g_origPre.load()) - base, reinterpret_cast<std::uintptr_t>(g_origPost.load()) - base);
    return true;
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
                candidate.preUpdates = 0;
                candidate.readOk = false;
                candidate.holder.store(holder, std::memory_order_release);
                slot = &candidate;
                break;
            }
        if (!slot) return;  // more stand-ins than slots: the rest keep the old path
        LOG_I(Anim, "animation drive on for stand-in {:08X}", actor->GetFormID());
    }
    std::scoped_lock lock(g_mtx);
    slot->values.count = std::min<int>(s.animCount, kMaxAnimFloats);
    slot->values.floats = s.anim;
    slot->values.bools = s.animBools;
}

void release(RE::Actor* actor) {
    if (!actor) return;
    const Holder* holder = static_cast<const Holder*>(actor);
    std::scoped_lock lock(g_mtx);
    if (Slot* slot = find(holder)) slot->holder.store(nullptr, std::memory_order_release);
}

void releaseAll() {
    std::scoped_lock lock(g_mtx);
    for (auto& s : g_slots) s.holder.store(nullptr, std::memory_order_release);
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
    }
    return out;
}

}  // namespace wp::plugin::anim_drive
