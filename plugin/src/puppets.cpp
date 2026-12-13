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

template <class... Args>
void callOn(RE::TESObjectREFR* ref, const char* fn, Args... args) {
    auto v = vm();
    const auto h = handleFor(ref);
    if (!v || !h) return;
    v->DispatchMethodCall(h, scriptName(ref), fn, RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{},
                          args...);
}

// Gives one reference its own display name (what the crosshair shows), without
// renaming the shared base NPC. Uses the same extra data the game uses for renamed items.
void setDisplayName(RE::TESObjectREFR* ref, const std::string& name) {
    if (!ref || !ref->extraList || name.empty()) return;
    auto* extra = ref->extraList->GetByType<RE::ExtraTextDisplayData>();
    if (!extra) {
        extra = new RE::ExtraTextDisplayData();  // value-initialized: pointers and counts are zero
        REX::EMPLACE_VTABLE(extra);
        extra->type = RE::ExtraTextDisplayData::TYPE;
        ref->extraList->AddExtra(extra);
    }
    extra->displayName = name.c_str();
    extra->ownerInstance = RE::ExtraTextDisplayData::DisplayDataType::kCustomName;
    extra->customNameLength = static_cast<std::uint16_t>(name.size());
}

}  // namespace

Puppets& Puppets::get() {
    static Puppets p;
    return p;
}

void Puppets::configure(const Settings& s) {
    setBaseForm(s.puppetBase);
    animSync_ = s.animSync;
    puppetAi_ = s.puppetAi;
    animFloats_.clear();
    animBools_.clear();
    for (const auto& n : s.animFloats)
        if (animFloats_.size() < static_cast<std::size_t>(kMaxAnimFloats)) animFloats_.emplace_back(n.c_str());
    for (const auto& n : s.animBools)
        if (animBools_.size() < 16) animBools_.emplace_back(n.c_str());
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
    it->second.appliedName.clear();
    REX::INFO("co-op: puppet for avatar {} is {:08X}", id, ref->GetFormID());
    if (auto* actor = ref->As<RE::Actor>()) prepare(actor, it->second);
}

// A puppet is someone else's character: it can't be shot (friendly fire comes with
// real combat sync in a later step) and doesn't react to hits.
void Puppets::prepare(RE::Actor* actor, Puppet& p) {
    callOn(actor, "SetGhost", true);
    callOn(actor, "IgnoreFriendlyHits", true);
    if (!puppetAi_) callOn(actor, "EnableAI", false, false);  // Actor.EnableAI(abEnable, abPauseVoice)
    p.appliedFlags = 0;
    if (!p.name.empty()) {
        setDisplayName(actor, p.name);
        p.appliedName = p.name;
    }
}

void Puppets::sync(const std::vector<RemoteView>& remotes) {
    // At the main menu or on a loading screen there is no world to place stand-ins in.
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    std::unordered_set<NetId> seen;
    for (const auto& view : remotes) {
        const auto& s = view.state;
        seen.insert(s.id);
        puppets_[s.id].name = view.name;
        auto it = puppets_.find(s.id);
        if (!it->second.handle && !it->second.pending && it->second.attempts == 0) {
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
        if (actor->IsDead(false)) {  // killed anyway (e.g. a mod ignored ghost): replace it
            REX::INFO("co-op: puppet for avatar {} died, respawning", s.id);
            remove(it->second);
            it->second = Puppet{};
            it->second.name = view.name;
            continue;
        }
        if (it->second.appliedName != it->second.name) {
            setDisplayName(actor, it->second.name);
            it->second.appliedName = it->second.name;
        }
        actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, s.pos.z), true);
        actor->SetHeading(s.yaw);
        if (animSync_) animate(actor, it->second, s);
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

// Copies the owner's behavior graph variables onto the stand-in, and mirrors sneaking and
// a drawn weapon through Papyrus (which goes through the game's own state changes).
void Puppets::animate(RE::Actor* actor, Puppet& p, const ActorState& s) {
    const auto floats = std::min<std::size_t>(s.animCount, animFloats_.size());
    for (std::size_t i = 0; i < floats; ++i) actor->SetGraphVariableFloat(animFloats_[i], s.anim[i]);
    for (std::size_t i = 0; i < animBools_.size(); ++i)
        actor->SetGraphVariableBool(animBools_[i], (s.animBools >> i) & 1u);

    const auto changed = static_cast<std::uint8_t>(s.flags ^ p.appliedFlags);
    if (changed & ActorFlags::kSneaking) {
        // Papyrus has StartSneaking but no stop: setting it again toggles sneak, like the key.
        callOn(actor, "StartSneaking");
    }
    if (changed & ActorFlags::kWeaponDrawn) {
        if (s.flags & ActorFlags::kWeaponDrawn) callOn(actor, "DrawWeapon");
        else callOn(actor, "SheatheWeapon");  // logged as missing in Papyrus.0.log if the game lacks it
    }
    p.appliedFlags = static_cast<std::uint8_t>(
        (p.appliedFlags & ~(ActorFlags::kSneaking | ActorFlags::kWeaponDrawn)) |
        (s.flags & (ActorFlags::kSneaking | ActorFlags::kWeaponDrawn)));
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
