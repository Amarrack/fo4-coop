#include "puppets.h"

#include <unordered_set>

// CommonLibF4 declares this destructor but does not define it; subclassing the
// callback functor needs a definition.
RE::BSScript::IStackCallbackFunctor::~IStackCallbackFunctor() = default;

namespace wp::plugin {
namespace {

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

std::size_t handleFor(RE::TESObjectREFR* ref) {
    auto v = vm();
    if (!v || !ref) return 0;
    return v->GetObjectHandlePolicy().GetHandleForObject(RE::BSScript::GetVMTypeID<RE::TESObjectREFR>(), ref);
}

// Receives the reference PlaceAtMe returns, on the Papyrus thread.
class SpawnCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit SpawnCallback(NetId id) : id_(id) {}

    void operator()(RE::BSScript::Variable result) override {
        auto* ref = RE::BSScript::UnpackVariable<RE::TESObjectREFR>(result);
        const NetId id = id_;
        F4SE::GetTaskInterface()->AddTask([id, ref] { Puppets::get().onSpawned(id, ref); });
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
    v->DispatchMethodCall(h, "ObjectReference", fn, RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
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
    entry.cooldown = kTickRate * 3;
    if (!player || !base || !v) {
        REX::WARN("co-op: cannot spawn puppet (player {}, base form {:08X} {}, vm {})", player != nullptr,
                  baseForm_, base != nullptr, v != nullptr);
        return;
    }
    const auto h = handleFor(player);
    if (!h) return;
    RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new SpawnCallback(id) };
    // ObjectReference.PlaceAtMe(Form akFormToPlace, int aiCount, bool abForcePersist,
    //                           bool abInitiallyDisabled, bool abDeleteWhenAble)
    if (v->DispatchMethodCall(h, "ObjectReference", "PlaceAtMe", cb, base, 1, true, false, false)) {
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
