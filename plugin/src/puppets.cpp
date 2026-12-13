#include "puppets.h"

#include <algorithm>
#include <unordered_set>

#include "main_thread.h"

// CommonLibF4 declares this destructor but does not define it; subclassing the
// callback functor needs a definition.
RE::BSScript::IStackCallbackFunctor::~IStackCallbackFunctor() = default;

namespace wp::plugin {
namespace {

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

// Papyrus handles are typed: an actor (the player, a puppet) must be addressed as
// Actor, not ObjectReference, or method calls on it fail and return None.
bool isActor(RE::TESObjectREFR* ref) { return ref && ref->As<RE::Actor>() != nullptr; }

const char* scriptName(RE::TESObjectREFR* ref) { return isActor(ref) ? "Actor" : "ObjectReference"; }

std::size_t handleFor(RE::TESObjectREFR* ref) {
    auto v = vm();
    if (!v || !ref) return 0;
    const std::uint32_t type = isActor(ref) ? RE::BSScript::kActor : RE::BSScript::kObjectReference;
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(type, ref);
    return h == handles.EmptyHandle() ? 0 : h;
}

// Receives the reference PlaceAtMe returns, on the Papyrus thread.
class SpawnCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit SpawnCallback(NetId id) : id_(id) {}

    void operator()(RE::BSScript::Variable result) override {
        // PlaceAtMe returns an ObjectReference, but for an NPC the object behind it is an
        // Actor, whose handle is typed Actor. CommonLibF4's UnpackVariable<TESObjectREFR>
        // asks for the ObjectReference type and fails, so resolve the handle by its own type.
        RE::TESObjectREFR* ref = nullptr;
        auto v = vm();
        if (!result.is<RE::BSScript::Object>()) {
            REX::WARN("co-op: PlaceAtMe returned None");
        } else if (auto obj = RE::BSScript::get<RE::BSScript::Object>(result); obj && v) {
            const auto& handles = v->GetObjectHandlePolicy();
            const auto handle = obj->GetHandle();
            std::uint32_t type = 0;
            if (handles.GetHandleType(handle, type))
                ref = static_cast<RE::TESObjectREFR*>(handles.GetObjectForHandle(type, handle));
            if (!ref) REX::WARN("co-op: PlaceAtMe result handle {:X} (type {}) did not resolve", handle, type);
        }
        const NetId id = id_;
        main_thread::post([id, ref] { Puppets::get().onSpawned(id, ref); });
    }
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    NetId id_;
};

void callOn(RE::TESObjectREFR* ref, const char* fn) {
    auto v = vm();
    const auto h = handleFor(ref);
    if (!v || !h) return;
    v->DispatchMethodCall(h, scriptName(ref), fn, RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
}

}  // namespace

Puppets& Puppets::get() {
    static Puppets p;
    return p;
}

void Puppets::spawn(NetId id) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* base = RE::TESForm::GetFormByID(baseForm_);
    auto v = vm();
    auto& entry = puppets_[id];
    if (entry.attempts >= 10) return;
    // Back off: 3 s, 6 s, 12 s, then every 30 s.
    entry.cooldown = kTickRate * std::min(30, 3 << std::min(entry.attempts, 3));
    ++entry.attempts;
    if (!player || !base || !v) {
        REX::WARN("co-op: cannot spawn puppet (player {}, base form {:08X} {}, vm {})", player != nullptr,
                  baseForm_, base != nullptr, v != nullptr);
        return;
    }
    const auto h = handleFor(player);
    if (!h) {
        REX::WARN("co-op: no Papyrus handle for the player");
        return;
    }
    RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new SpawnCallback(id) };
    // Pack the base by its real type (ActorBase for an NPC). Packed as plain TESForm it gets
    // a Form-typed handle, the same mismatch that broke the player handle, and likely
    // reaches Papyrus as None.
    auto* npc = base->As<RE::TESNPC>();
    const bool useActorCall = npc && (entry.attempts % 2 == 0);  // alternate the two Papyrus calls
    REX::INFO("co-op: placing base form {:08X} (form type {}) with {}, attempt {}", baseForm_,
              static_cast<int>(base->GetFormType()), useActorCall ? "PlaceActorAtMe" : "PlaceAtMe", entry.attempts);
    bool dispatched = false;
    if (useActorCall) {
        // ObjectReference.PlaceActorAtMe(ActorBase akActorToPlace, int aiLevelMod, EncounterZone akZone)
        dispatched = v->DispatchMethodCall(h, scriptName(player), "PlaceActorAtMe", cb, npc, 4,
                                           static_cast<RE::BGSEncounterZone*>(nullptr));
    } else if (npc) {
        // ObjectReference.PlaceAtMe(Form, int aiCount, bool abForcePersist, bool abInitiallyDisabled, bool abDeleteWhenAble)
        dispatched = v->DispatchMethodCall(h, scriptName(player), "PlaceAtMe", cb, npc, 1, false, false, false);
    } else {
        dispatched = v->DispatchMethodCall(h, scriptName(player), "PlaceAtMe", cb, base, 1, false, false, false);
    }
    if (dispatched) {
        entry.pending = true;
        REX::INFO("co-op: spawning puppet for avatar {}", id);
    }
}

void Puppets::onSpawned(NetId id, RE::TESObjectREFR* ref) {
    auto it = puppets_.find(id);
    if (!ref) {
        REX::WARN("co-op: PlaceAtMe returned nothing for avatar {}", id);
        if (it != puppets_.end()) it->second.pending = false;  // retried after the cooldown
        return;
    }
    if (it == puppets_.end()) {  // the player left while we were spawning
        callOn(ref, "Delete");
        return;
    }
    it->second.handle = ref->GetHandle();
    it->second.pending = false;
    REX::INFO("co-op: puppet for avatar {} is {:08X}", id, ref->GetFormID());
}

void Puppets::sync(const std::vector<ActorState>& remotes) {
    std::unordered_set<NetId> seen;
    for (const auto& s : remotes) {
        seen.insert(s.id);
        auto it = puppets_.find(s.id);
        if (it == puppets_.end()) {
            spawn(s.id);
            continue;
        }
        if (it->second.pending) continue;
        auto ref = it->second.handle.get();
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (!actor) {
            if (--it->second.cooldown <= 0) spawn(s.id);
            continue;
        }
        actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, s.pos.z), true);
        actor->SetHeading(s.yaw);
    }
    for (auto it = puppets_.begin(); it != puppets_.end();) {
        if (seen.contains(it->first)) {
            ++it;
            continue;
        }
        remove(it->second);
        it = puppets_.erase(it);
    }
}

void Puppets::remove(Puppet& p) {
    if (auto ref = p.handle.get()) {
        callOn(ref.get(), "Disable");
        callOn(ref.get(), "Delete");
    }
}

void Puppets::clear() {
    for (auto& [id, p] : puppets_) remove(p);
    puppets_.clear();
}

}  // namespace wp::plugin
