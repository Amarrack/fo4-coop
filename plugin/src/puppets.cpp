#include "puppets.h"
#include "diag.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <type_traits>
#include <cctype>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "looks.h"
#include "main_thread.h"

// CommonLibF4 declares this destructor but does not define it; subclassing the
// callback functor needs a definition.
RE::BSScript::IStackCallbackFunctor::~IStackCallbackFunctor() = default;

namespace wp::plugin {
namespace {

using CallbackPtr = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>;

constexpr std::uint32_t kXMarker = 0x0000003B;
constexpr float kSnapDistance = 600.0f;    // farther than this: jump instead of walking
constexpr float kHeightSlack = 150.0f;     // teleport mode keeps the game's own height within this
constexpr float kFollowSnapDistance = 1500.0f;  // walking modes: jump only when this far behind
constexpr float kMinFollowGap = 100.0f;  // follow mode never aims closer than this to us
constexpr float kArriveDistance = 80.0f;   // closer than this and not moving: stand still

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

// Papyrus handles are typed: an actor (the player, a stand-in) must be addressed as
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

// Papyrus passes a form as a script object bound to it. When the form has none yet,
// CommonLibF4's packing creates one through IVirtualMachine::CreateObject, but it calls
// the wrong one of the two CreateObject overloads (their declaration order doesn't match
// the game's vtable), which crashed the game (crash reports from 72f7e64: our ESL NPC,
// a Leather Chest Piece). So we create and bind the object first, through the right
// slot; the packing then finds it and never reaches the broken call.
std::size_t g_createObjectSlot = 0x17;  // CreateObject(name, out object); INI papyrus_create_slot
std::unordered_map<std::size_t, RE::BSTSmartPointer<RE::BSScript::Object>> g_keepAlive;  // game thread

bool ensureBound(const RE::TESForm* form, std::uint32_t typeId) {
    auto v = vm();
    if (!v || !form) return false;
    RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> typeInfo;
    if (!v->GetScriptObjectType(typeId, typeInfo) || !typeInfo) return false;
    auto& handles = v->GetObjectHandlePolicy();
    const auto handle = handles.GetHandleForObject(typeId, form);
    if (handle == handles.EmptyHandle()) return false;
    RE::BSTSmartPointer<RE::BSScript::Object> object;
    if (v->FindBoundObject(handle, typeInfo->name.c_str(), false, object, false) && object) return true;
    LOG_D(Papyrus, "step: binding a script object to {:08X} (type {}, slot {:X})", form->GetFormID(), typeId,
              g_createObjectSlot);
    using create_t = bool (*)(RE::BSScript::IVirtualMachine*, const RE::BSFixedString&,
                              RE::BSTSmartPointer<RE::BSScript::Object>&);
    auto* vtable = *reinterpret_cast<std::uintptr_t* const*>(v.get());
    const auto create = reinterpret_cast<create_t>(vtable[g_createObjectSlot]);
    if (!create(v.get(), typeInfo->name, object) || !object) {
        LOG_W(Papyrus, "could not make a script object for {:08X}", form->GetFormID());
        return false;
    }
    v->GetObjectBindPolicy().BindObject(object, handle);
    // Hold on to it: an object nothing else references is released again, and the
    // retest logs showed our stand-ins needing a new one every few seconds.
    g_keepAlive[handle] = object;
    return true;
}

// The script object bound to `ref` as `className`, if any (diagnostics and manual packing).
RE::BSTSmartPointer<RE::BSScript::Object> boundObject(RE::TESObjectREFR* ref, const char* className) {
    RE::BSTSmartPointer<RE::BSScript::Object> object;
    auto v = vm();
    const auto h = handleFor(ref);
    if (v && h) v->FindBoundObject(h, className, false, object, false);
    return object;
}

// A callback that does nothing. Retest 3's Papyrus log had the game see our first
// KeepOffsetFromActor with no arguments at all ("Expected 1, got 0"), while calls
// sent with a callback (PlaceActorAtMe) always got theirs. So a refused call is
// tried again with one of these.
class NoopCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    void operator()(RE::BSScript::Variable) override {}
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}
};
int g_callbackRetryLogs = 0;

template <class A>
void prebind(A a) {
    if constexpr (std::is_pointer_v<A>) {
        using T = std::remove_cv_t<std::remove_pointer_t<A>>;
        if constexpr (std::is_base_of_v<RE::TESForm, T> && requires { T::TYPE_ID; })
            if (a) ensureBound(a, static_cast<std::uint32_t>(T::TYPE_ID));
    }
}

template <class... Args>
bool callOn(RE::TESObjectREFR* ref, const char* fn, CallbackPtr cb, Args... args) {
    auto v = vm();
    const auto h = handleFor(ref);
    if (!v || !h) {
        LOG_W(Papyrus, "{} on {:08X} not sent: {}", fn, ref ? ref->GetFormID() : 0u, !v ? "no Papyrus VM" : "no handle");
        return false;
    }
    (prebind(args), ...);
    ++diag::counters().papyrusCalls;
    bool ok = v->DispatchMethodCall(h, scriptName(ref), fn, cb, args...);
    if (!ok) {
        // The call goes to the script object bound to `ref`. The game binds one only to
        // references whose base carries scripts (settlers do, our ESL stand-ins don't),
        // and without one the VM refuses every call (two-PC test, Dec 14: 256 refusals
        // on the ESL stand-in, so it never walked). Bind one ourselves and try again.
        // Only after a refusal, so references the game already bound are left alone.
        if (ensureBound(ref, isActor(ref) ? RE::BSScript::kActor : RE::BSScript::kObjectReference)) {
            LOG_D(Papyrus, "step: bound a script object to {:08X}; retrying {}", ref->GetFormID(), fn);
            ok = v->DispatchMethodCall(h, scriptName(ref), fn, cb, args...);
        }
    }
    if (!ok && !cb) {
        ok = v->DispatchMethodCall(h, scriptName(ref), fn, CallbackPtr{new NoopCallback}, args...);
        if (g_callbackRetryLogs < 20) {
            ++g_callbackRetryLogs;
            LOG_I(Papyrus, "{} on {:08X} retried with a callback: {}", fn, ref->GetFormID(), ok ? "ACCEPTED" : "refused");
        }
    }
    LOG_T(Papyrus, "{} on {:08X} ({} args{}): {}", fn, ref->GetFormID(), sizeof...(Args), cb ? ", callback" : "",
          ok ? "queued" : "REFUSED");
    if (!ok) LOG_W(Papyrus, "the Papyrus VM refused {} on {:08X}", fn, ref->GetFormID());
    return ok;
}

// Actor.KeepOffsetFromActor(Actor arTarget, float afOffsetX, afOffsetY, afOffsetZ,
//   afOffsetAngleX, afOffsetAngleY, afOffsetAngleZ, afCatchUpRadius, afFollowRadius)
// The retests had the VM refuse this call every time, while calls without an object
// argument (DrawWeapon, Enable) went through on the same stand-in. So the target is
// packed by hand here, as the script object already bound to it, and a refusal logs
// what was and wasn't found.
// The parameters of a script method as this game's VM has them (name, raw type).
struct MethodParam {
    std::string name;
    bool        isObject = false;
    int         rawType = 0;
};
std::optional<std::vector<MethodParam>> methodParams(const char* className, const char* fnName) {
    auto v = vm();
    if (!v) return std::nullopt;
    RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> type;
    if (!v->GetScriptObjectType(RE::BSFixedString(className), type) || !type) return std::nullopt;
    const RE::BSFixedString wanted(fnName);
    for (auto* t = type.get(); t; t = t->parentTypeInfo.get()) {
        const auto* funcs = t->GetMemberFuncIter();
        for (std::uint32_t i = 0; i < t->GetNumMemberFuncs(); ++i) {
            const auto& f = funcs[i].func;
            if (!f || f->GetName() != wanted) continue;
            std::vector<MethodParam> out;
            for (std::uint32_t k = 0; k < f->GetParamCount(); ++k) {
                RE::BSFixedString name;
                RE::BSScript::TypeInfo info;
                f->GetParam(k, name, info);
                MethodParam mp;
                mp.name = name.c_str();
                mp.rawType = static_cast<int>(info.GetRawType());
                mp.isObject = info.GetRawType() == RE::BSScript::TypeInfo::RawType::kObject;
                out.push_back(std::move(mp));
            }
            return out;
        }
    }
    return std::nullopt;
}

bool keepOffsetFromActor(RE::Actor* actor, RE::Actor* target, float ox, float oy, float angleZ, float catchUp,
                         float followRadius) {
    // Pack exactly the parameters this game's KeepOffsetFromActor has, by name: we
    // assumed Skyrim's nine and every call was refused.
    static std::optional<std::vector<MethodParam>> sig;
    static bool looked = false;
    if (!looked) {
        looked = true;
        sig = methodParams("Actor", "KeepOffsetFromActor");
        if (!sig) LOG_W(Papyrus, "Actor.KeepOffsetFromActor: not found in the VM's Actor type");
        else {
            std::string text;
            for (const auto& mp : *sig) text += std::format("{}{} (type {})", text.empty() ? "" : ", ", mp.name, mp.rawType);
            LOG_I(Papyrus, "Actor.KeepOffsetFromActor has {} parameters: {}", sig->size(), text);
        }
    }
    auto v = vm();
    const auto h = handleFor(actor);
    if (!v || !h || !target) return false;
    auto self = boundObject(actor, "Actor");
    if (!self && ensureBound(actor, RE::BSScript::kActor)) self = boundObject(actor, "Actor");
    auto other = boundObject(target, "Actor");
    if (!other && ensureBound(target, RE::BSScript::kActor)) other = boundObject(target, "Actor");
    ++diag::counters().papyrusCalls;
    // Values by parameter name (lower case); anything else we don't know gets 0.
    auto valueFor = [&](std::string n) -> float {
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (n == "afoffsetx") return ox;
        if (n == "afoffsety") return oy;
        if (n == "afoffsetanglez") return angleZ;
        if (n == "afcatchupradius") return catchUp;
        if (n == "affollowradius") return followRadius;
        return 0.0f;
    };
    std::vector<MethodParam> params;
    if (sig) params = *sig;
    else params = {{"arTarget", true}, {"afOffsetX"}, {"afOffsetY"}, {"afOffsetZ"}, {"afOffsetAngleX"},
                   {"afOffsetAngleY"}, {"afOffsetAngleZ"}, {"afCatchUpRadius"}, {"afFollowRadius"}};
    std::vector<float> floats;
    for (const auto& mp : params) floats.push_back(mp.isObject ? 0.0f : valueFor(mp.name));
    const auto pack = [other, params, floats](RE::BSScrapArray<RE::BSScript::Variable>& a) {
        a = RE::BSScrapArray<RE::BSScript::Variable>{static_cast<std::uint32_t>(params.size())};
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (params[i].isObject) {
                if (other) a.at(static_cast<std::uint32_t>(i)) = other;
                else a.at(static_cast<std::uint32_t>(i)) = nullptr;
            } else {
                a.at(static_cast<std::uint32_t>(i)) = floats[i];
            }
        }
        return true;
    };
    bool ok = v->DispatchMethodCall(h, RE::BSFixedString("Actor"), RE::BSFixedString("KeepOffsetFromActor"), pack,
                                    RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
    if (!ok) {
        ok = v->DispatchMethodCall(h, RE::BSFixedString("Actor"), RE::BSFixedString("KeepOffsetFromActor"), pack,
                                   CallbackPtr{new NoopCallback});
        static int logs = 0;
        if (logs++ < 5) LOG_I(Papyrus, "KeepOffsetFromActor retried with a callback: {}", ok ? "ACCEPTED" : "refused");
    }
    static int detailed = 0;
    if (!ok && detailed++ < 5)
        LOG_W(Papyrus, "KeepOffsetFromActor refused on {:08X}: handle {:X}, own Actor object {}, target {:08X} handle {:X} "
                       "Actor object {}, ObjectReference object {}",
              actor->GetFormID(), h, self ? "found" : "MISSING", target->GetFormID(), handleFor(target),
              other ? "found" : "MISSING", boundObject(actor, "ObjectReference") ? "found" : "missing");
    LOG_T(Papyrus, "KeepOffsetFromActor on {:08X}: {}", actor->GetFormID(), ok ? "queued" : "REFUSED");
    return ok;
}

// Fire and forget: no callback.
template <class... Args>
bool fire(RE::TESObjectREFR* ref, const char* fn, Args... args) {
    return callOn(ref, fn, CallbackPtr{}, args...);
}

// Calls fn(form, rest...) with the form packed as its own Papyrus type (Armor,
// Weapon), which Papyrus checks against the parameter type.
template <class... Args>
bool callWithItem(RE::Actor* actor, const char* fn, CallbackPtr cb, std::uint32_t formId, Args... rest) {
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return false;
    if (auto* armor = form->As<RE::TESObjectARMO>()) return callOn(actor, fn, cb, armor, rest...);
    if (auto* weapon = form->As<RE::TESObjectWEAP>()) return callOn(actor, fn, cb, weapon, rest...);
    return false;
}

class SpawnCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    SpawnCallback(NetId id, std::uint32_t gen) : id_(id), gen_(gen) {}

    void operator()(RE::BSScript::Variable result) override {
        // The result's handle is typed by the object behind it (Actor for an NPC), so
        // resolve it by its own type rather than as ObjectReference.
        RE::TESObjectREFR* ref = nullptr;
        auto v = vm();
        if (result.is<RE::BSScript::Object>() && v) {
            if (auto obj = RE::BSScript::get<RE::BSScript::Object>(result)) {
                const auto& handles = v->GetObjectHandlePolicy();
                const auto handle = obj->GetHandle();
                std::uint32_t type = 0;
                if (handles.GetHandleType(handle, type))
                    ref = static_cast<RE::TESObjectREFR*>(handles.GetObjectForHandle(type, handle));
            }
        }
        const NetId id = id_;
        const auto gen = gen_;
        main_thread::post([id, gen, ref] { Puppets::get().onSpawned(id, gen, ref); });
    }
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    NetId id_;
    std::uint32_t gen_;
};

// Tells the game thread a Papyrus call finished (or failed), so the next can start.
class DoneCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    enum class Kind { Job, Path };
    DoneCallback(NetId id, std::uint32_t gen, Kind kind) : id_(id), gen_(gen), kind_(kind) {}

    void operator()(RE::BSScript::Variable) override {
        const NetId id = id_;
        const auto gen = gen_;
        if (kind_ == Kind::Job) main_thread::post([id, gen] { Puppets::get().onJobDone(id, gen); });
        else main_thread::post([id, gen] { Puppets::get().onPathDone(id, gen); });
    }
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    NetId id_;
    std::uint32_t gen_;
    Kind kind_;
};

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

// Creates a reference directly through the engine, next to the player's cell.
RE::ObjectRefHandle placeNative(RE::TESBoundObject* object, const RE::NiPoint3& pos, float yaw) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* dh = RE::TESDataHandler::GetSingleton();
    auto* cell = player ? player->parentCell : nullptr;
    if (!object || !dh || !cell) return {};
    RE::NEW_REFR_DATA data;
    data.location = pos;
    data.direction = RE::NiPoint3(0.0f, 0.0f, yaw);
    data.object = object;
    if (cell->IsInterior()) data.interior = cell;
    else data.world = cell->worldSpace;
    return dh->CreateReferenceAtLocation(data);
}

// What a stand-in's 3D holds: nodes, drawable shapes and how many of those are hidden,
// plus the names of the top-level parts, to tell "no body or head built" from "hidden".
struct Tree3D {
    int nodes = 0, shapes = 0, culledShapes = 0;
    std::string top;
};
void walk3D(RE::NiAVObject* obj, Tree3D& t, int depth) {
    if (!obj || depth > 64) return;
    if (obj->IsGeometry()) {
        ++t.shapes;
        if (obj->GetAppCulled()) ++t.culledShapes;
    }
    if (auto* node = obj->IsNode()) {
        ++t.nodes;
        for (auto& child : node->children) {
            if (!child) continue;
            if (depth == 0 && t.top.size() < 400) {
                t.top += child->GetName().c_str();
                t.top += child->GetAppCulled() ? "(hidden) " : " ";
            }
            walk3D(child.get(), t, depth + 1);
        }
    }
}

// What the stand-in is doing, for tracking down poses we didn't ask for (sitting, kneeling).
void logState(RE::Actor* actor, const ActorState& s, int animWrites, bool following) {
    static const RE::BSFixedString kSpeed{"Speed"}, kDirection{"Direction"};
    float speed = -1.f, direction = -1.f;
    actor->GetGraphVariableImplFloat(kSpeed, speed);
    actor->GetGraphVariableImplFloat(kDirection, direction);
    const auto pos = actor->GetPosition();
    const float off = std::hypot(pos.x - s.pos.x, pos.y - s.pos.y);
    LOG_D(Sync, "state avatar {} ({:08X}): at ({:.0f}, {:.0f}, {:.0f}) heading {:.2f}, player at ({:.0f}, {:.0f}, {:.0f}) "
                "heading {:.2f}, {:.1f} m apart, height diff {:.0f}; cell {:08X}; sit/sleep {}, life {}, knock {}, "
                "sneaking {} (wants {}), weapon drawn {} (wants {}), player hp {:.2f}, graph Speed {:.0f} Direction {:.2f}, "
                "our graph writes {}, 3D {}, disabled {}, following {}",
          s.id, actor->GetFormID(), pos.x, pos.y, pos.z, actor->data.angle.z, s.pos.x, s.pos.y, s.pos.z, s.yaw,
          off / 70.f, pos.z - s.pos.z, actor->parentCell ? actor->parentCell->GetFormID() : 0u,
          static_cast<int>(actor->DoGetSitSleepState()), static_cast<int>(actor->lifeState),
          static_cast<int>(actor->knockState), actor->IsSneaking(), (s.flags & ActorFlags::kSneaking) != 0,
          actor->GetWeaponMagicDrawn(), (s.flags & ActorFlags::kWeaponDrawn) != 0, s.health, speed, direction,
          animWrites, actor->Get3D() != nullptr, actor->IsDisabled(), following);
}

float dist2d(const RE::NiPoint3& a, const Vec3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

}  // namespace

Puppets& Puppets::get() {
    static Puppets p;
    return p;
}

void Puppets::configure(const Settings& s) {
    baseForm_ = s.puppetBase;
    animSync_ = s.animSync;
    puppetAi_ = s.puppetAi;
    slideAiOff_ = s.slideAiOff;
    animMoveStart_ = s.animMoveStart.c_str();
    animMoveStop_ = s.animMoveStop.c_str();
    customBase_ = s.puppetCustomBase;
    standinPlugin_ = s.standinPlugin;
    syncLooks_ = s.syncLooks;
    syncGear_ = s.syncGear;
    syncMods_ = s.syncMods;
    syncWeapons_ = s.syncWeapons;
    gearSkip_ = s.gearSkip;
    gearLimit_ = s.gearLimit;
    stateEvery_ = s.standinStateEvery;
    driftWarnMeters_ = s.driftWarnMeters;
    gearHead_ = s.gearHead;
    gearHidden_ = s.gearHidden;
    g_createObjectSlot = s.papyrusCreateSlot;
    nativeGear_ = s.gearMethod == "native";
    standinTraits_ = s.standinTraits;
    runtimeHead_ = s.standinRuntimeHead;
    // Say whether the stand-in plugin is loaded, whatever standin_plugin is set to.
    if (auto* dh = RE::TESDataHandler::GetSingleton()) {
        const auto index = dh->GetLoadedLightModIndex("WastelandParty.esl");
        int found = 0;
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            if (dh->LookupForm<RE::TESNPC>(0x800 + slot, "WastelandParty.esl")) ++found;
        if (auto* first = dh->LookupForm<RE::TESNPC>(0x800, "WastelandParty.esl"))
            LOG_I(Spawn, "stand-in record {}", looks::describeBase(first));
        if (auto* traits = dh->LookupForm<RE::TESNPC>(0x810, "WastelandParty.esl"))
            LOG_I(Spawn, "stand-in record (settler face) {}", looks::describeBase(traits));
        else if (index)
            LOG_W(Spawn, "this WastelandParty.esl is older (no settler-face stand-ins); use the one from this build");
        if (index)
            LOG_I(Spawn, "WastelandParty.esl loaded (light slot FE{:03X}), {} of 4 stand-ins found; standin_plugin = {}",
                      *index, found, standinPlugin_ ? 1 : 0);
        else
            LOG_I(Spawn, "WastelandParty.esl is NOT loaded (enable it in your mod manager); standin_plugin = {}",
                      standinPlugin_ ? 1 : 0);
    }
    moveMode_ = s.moveMode == "teleport" ? MoveMode::Teleport : s.moveMode == "path" ? MoveMode::Path : MoveMode::Follow;
    nativeSpawn_ = s.spawnMethod == "engine";
    templateFromPlayer_ = s.standinTemplate != "puppet_base";
    lookParts_ = s.lookParts;
    animFloats_.clear();
    animBools_.clear();
    for (const auto& n : s.animFloats)
        if (animFloats_.size() < static_cast<std::size_t>(kMaxAnimFloats)) animFloats_.emplace_back(n.c_str());
    for (const auto& n : s.animBools)
        if (animBools_.size() < 16) animBools_.emplace_back(n.c_str());
}

void Puppets::spawn(NetId id, const RemoteView& view) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* tmplForm = RE::TESForm::GetFormByID(baseForm_);
    auto* tmpl = tmplForm ? tmplForm->As<RE::TESNPC>() : nullptr;
    auto& p = puppets_[id];
    if (p.attempts >= 10) return;
    // Back off: 3 s, 6 s, 12 s, then every 30 s.
    p.cooldown = kTickRate * std::min(30, 3 << std::min(p.attempts, 3));
    ++p.attempts;
    if (!player || !tmpl) {
        LOG_W(Spawn, "cannot spawn stand-in (player {}, template {:08X} is an NPC: {})", player != nullptr,
                  baseForm_, tmpl != nullptr);
        return;
    }

    // Each stand-in gets its own base NPC: no AI, no voice, and its player's look.
    const Appearance* look = syncLooks_ && view.look ? view.look.get() : nullptr;
    if (customBase_ && (!p.base || p.lookRevision != (look ? look->revision : 0))) {
        // The player's own base is a complete human (no templates) whose face the game
        // builds at runtime; the settler gets its looks from templates instead.
        RE::TESNPC* source = tmpl;
        if (templateFromPlayer_)
            if (auto* own = player->GetNPC()) source = own;
        p.base = looks::makeStandInBase(source, look, lookParts_);
        p.lookRevision = look ? look->revision : 0;
    }
    RE::TESNPC* base = p.base ? p.base : tmpl;

    // Preferred: this player's blank stand-in from WastelandParty.esl, a real record the
    // game loaded itself, with the player's look written onto it.
    if (standinPlugin_) {
        auto* dh = RE::TESDataHandler::GetSingleton();
        const auto slot = static_cast<std::uint32_t>(view.owner == kNoPlayer ? 0 : view.owner % 4);
        const std::uint32_t first = standinTraits_ ? 0x810 : 0x800;
        auto* own = dh ? dh->LookupForm<RE::TESNPC>(first + slot, "WastelandParty.esl") : nullptr;
        if (own) {
            // Fill what the record leaves empty from our own base, which is known to work.
            auto* mine = player->GetNPC();
            if (!own->cl && mine && mine->cl) {
                LOG_D(Spawn, "step: stand-in record has no class; using ours ({:08X})", mine->cl->GetFormID());
                own->cl = mine->cl;
            }
            if (!own->formSkin && own->formRace && own->formRace->formSkin) {
                LOG_D(Spawn, "step: stand-in record has no skin; using the race's ({:08X})",
                          own->formRace->formSkin->GetFormID());
                own->formSkin = own->formRace->formSkin;
            }
            if (!standinTraits_ && look && p.lookRevision != look->revision) {
                LOG_D(Spawn, "step: writing the player's look onto stand-in record {:08X}", own->GetFormID());
                looks::applyLook(own, *look, lookParts_);
            }
            p.lookRevision = look ? look->revision : 0;
            base = own;
        } else if (!warnedNoPlugin_) {
            warnedNoPlugin_ = true;
            LOG_W(Spawn, "WastelandParty.esl is not active; using {:08X} as the stand-in", base->GetFormID());
        }
    }
    const auto gen = ++p.generation;

    // Where its player is, or beside us if we don't know yet.
    RE::NiPoint3 pos = player->GetPosition();
    if (view.state.pos.x != 0.f || view.state.pos.y != 0.f) pos = RE::NiPoint3(view.state.pos.x, view.state.pos.y, view.state.pos.z);
    else pos.x += 100.f;

    // Our own records (from the ESL or made at runtime) have no face file from the
    // Creation Kit; as face presets, the game builds their head itself.
    const bool ours = base != tmpl && !(standinPlugin_ && standinTraits_);
    if (ours && runtimeHead_ && !base->actorData.actorBaseFlags.any(RE::ACTOR_BASE_DATA::Flag::kIsChargenFacePreset)) {
        LOG_D(Spawn, "step: marking {:08X} as a face preset (head built at runtime)", base->GetFormID());
        base->actorData.actorBaseFlags.set(RE::ACTOR_BASE_DATA::Flag::kIsChargenFacePreset);
    }
    LOG_I(Spawn, "base {}", looks::describeBase(base));
    // PlaceActorAtMe (spawn_method = papyrus) is the default for every base again: its crash
    // was the form-packing bug fixed in a47ba4e, and engine placement leaves our stand-ins
    // invisible (a47ba4e test, 7360a6a).
    const bool engine = nativeSpawn_;
    LOG_I(Spawn, "spawning stand-in for avatar {} from base {:08X} ({}), attempt {}", id, base->GetFormID(),
              engine ? "engine" : "PlaceActorAtMe", p.attempts);
    if (engine) {
        LOG_D(Spawn, "step: CreateReferenceAtLocation({:08X})", base->GetFormID());
        if (auto handle = placeNative(base, pos, view.state.yaw); handle.get()) {
            onSpawned(id, gen, handle.get().get());
            return;
        }
        LOG_W(Spawn, "engine placement failed; trying PlaceActorAtMe");
    }
    // Papyrus PlaceActorAtMe(ActorBase, int aiLevelMod, EncounterZone akZone).
    CallbackPtr cb{new SpawnCallback(id, gen)};
    LOG_D(Spawn, "step: PlaceActorAtMe({:08X})", base->GetFormID());
    if (callOn(player, "PlaceActorAtMe", cb, base, 4, static_cast<RE::BGSEncounterZone*>(nullptr))) p.pending = true;
}

void Puppets::onSpawned(NetId id, std::uint32_t generation, RE::TESObjectREFR* ref) {
    auto it = puppets_.find(id);
    if (it == puppets_.end() || it->second.generation != generation) {  // left, or respawned since
        if (ref) {
            fire(ref, "Disable");
            fire(ref, "Delete");
        }
        return;
    }
    auto& p = it->second;
    p.pending = false;
    if (!ref) {
        LOG_W(Spawn, "no stand-in came back for avatar {}", id);
        return;  // retried after the cooldown
    }
    p.handle = ref->GetHandle();
    p.aliveTicks = 0;
    p.checked3D = false;
    p.appliedName.clear();
    p.gearRevision = 0;
    p.wornItems.clear();
    p.jobs.clear();
    p.jobRunning = false;
    p.pathRunning = false;
    p.readyTicks = 0;
    p.jobGap = 0;
    p.sneakWant = -1;
    p.sneakTries = 0;
    p.strippedOutfit = false;
    ++diag::counters().spawns;
    LOG_I(Spawn, "stand-in for avatar {} ('{}') is {:08X}; step: prepare", id, p.name, ref->GetFormID());

    if (auto* actor = ref->As<RE::Actor>()) prepare(actor, p);
}

// A stand-in is someone else's character: it can't be shot (friendly fire comes with
// combat sync), can't be talked to or used, and only does what its player does.
void Puppets::prepare(RE::Actor* actor, Puppet& p) {
    fire(actor, "SetGhost", true);
    fire(actor, "IgnoreFriendlyHits", true);
    fire(actor, "BlockActivation", true, true);  // no talk, trade, recruit or pickpocket prompt
    // Path mode needs the AI to walk; the stand-in's base has no packages, so it does nothing else.
    // Follow and Path modes need the AI to walk; puppet_ai = 0 only applies to exact placement.
    if (!puppetAi_ && moveMode_ == MoveMode::Teleport) fire(actor, "EnableAI", false, false);
    if (customBase_ && syncGear_)
        p.jobs.push_back({"RemoveAllItems", [](RE::Actor* a, CallbackPtr cb) {  // start from nothing; gear follows
            return callOn(a, "RemoveAllItems", cb, static_cast<RE::TESObjectREFR*>(nullptr), false);
        }});
    if (!p.name.empty()) {
        setDisplayName(actor, p.name);
        p.appliedName = p.name;
    }
    LOG_D(Spawn, "step: prepare done");
}

void Puppets::sync(const std::vector<RemoteView>& remotes) {
    // At the main menu or on a loading screen there is no world to place stand-ins in.
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;

    std::unordered_set<NetId> seen;
    for (const auto& view : remotes) {
        const auto& s = view.state;
        seen.insert(s.id);
        auto& p = puppets_[s.id];
        p.name = view.name;
        if (!p.handle && !p.pending && p.attempts == 0) {
            spawn(s.id, view);
            continue;
        }
        if (p.pending) continue;
        auto ref = p.handle.get();
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (!actor) {
            if (--p.cooldown <= 0) spawn(s.id, view);
            continue;
        }
        if (actor->IsDead(false)) {  // killed anyway (e.g. a mod ignored ghost): replace it
            LOG_I(Spawn, "stand-in for avatar {} died, respawning", s.id);
            remove(p);
            p.handle = {};
            p.attempts = 0;
            continue;
        }
        // A new look needs a new base NPC, so the stand-in is rebuilt (rare: joins, barber).
        const std::uint32_t lookRev = view.look ? view.look->revision : 0;
        if ((customBase_ || standinPlugin_) && syncLooks_ && lookRev != p.lookRevision) {
            LOG_I(Looks, "look for avatar {} changed, rebuilding its stand-in", s.id);
            remove(p);
            p.handle = {};
            p.attempts = 0;
            spawn(s.id, view);
            continue;
        }
        // Three seconds in, say whether the stand-in has a body to draw; if not, reload it once.
        if (!p.checked3D && ++p.aliveTicks >= 3 * kTickRate) {
            p.checked3D = true;
            LOG_D(Spawn, "step: 3D check");
            auto* obj = actor->Get3D();
            const auto* npc = actor->GetNPC();
            LOG_I(Spawn, "stand-in {:08X} 3D {}, culled {}, scale {:.2f}, base height {:.2f}, disabled {}",
                      actor->GetFormID(), obj ? "loaded" : "MISSING", obj && obj->GetAppCulled(),
                      obj ? obj->GetWorldTransform().scale : 0.f, npc ? npc->height : 0.f, actor->IsDisabled());
            if (obj) {
                Tree3D t;
                walk3D(obj, t, 0);
                LOG_I(Spawn, "stand-in 3D: {} nodes, {} shapes ({} hidden); top: {}", t.nodes, t.shapes,
                          t.culledShapes, t.top);
            }
            if (!obj) {
                LOG_W(Spawn, "stand-in has no 3D; disabling and enabling it to reload");
                p.jobs.push_front({"Enable", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Enable", cb, false); }});
                p.jobs.push_front({"Disable", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Disable", cb, false); }});
            }
        }
        if (p.appliedName != p.name) {
            setDisplayName(actor, p.name);
            p.appliedName = p.name;
        }
        if (stateEvery_ > 0 && ++p.stateTicks >= stateEvery_ * kTickRate) {
            p.stateTicks = 0;
            logState(actor, s, p.animWrites, p.following);
            p.animWrites = 0;
        }
        trackDrift(actor, p, s);
        move(actor, p, s);
        animate(actor, p, s);
        // Gear goes on only once the body has loaded and settled for two seconds: equipping
        // onto a stand-in whose 3D is still being built is the prime suspect in the gear crash.
        if (actor->Get3D()) ++p.readyTicks;
        else p.readyTicks = 0;
        if (syncGear_ && p.readyTicks >= 2 * kTickRate && view.gear && view.gear->revision != p.gearRevision) {
            applyGear(p, actor, *view.gear);
            p.gearRevision = view.gear->revision;
        }
        pumpJobs(s.id, p);
    }
    if (++debugTicks_ >= kTickRate / 2) {
        debugTicks_ = 0;
        std::vector<std::string> lines;
        for (const auto& view : remotes) {
            auto it = puppets_.find(view.state.id);
            if (it == puppets_.end()) continue;
            const auto& p = it->second;
            auto ref = p.handle.get();
            auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
            if (!actor) {
                lines.push_back(std::format("avatar {} '{}': no stand-in ({}, attempt {})", view.state.id, p.name,
                                            p.pending ? "spawning" : "waiting", p.attempts));
                continue;
            }
            const auto pos = actor->GetPosition();
            lines.push_back(std::format(
                "avatar {} '{}' {:08X}: {:.1f} m from player, 3D {}, following {}, sneaking {}, gear rev {}, "
                "{} jobs queued{}",
                view.state.id, p.name, actor->GetFormID(), dist2d(pos, view.state.pos) / 70.f,
                actor->Get3D() != nullptr, p.following, actor->IsSneaking(), p.gearRevision, p.jobs.size(),
                p.driftTicks >= kTickRate ? std::format(", DRIFTING {:.0f} s", static_cast<float>(p.driftTicks) / kTickRate) : ""));
        }
        std::scoped_lock lock(debugMtx_);
        debugLines_ = std::move(lines);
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

void Puppets::move(RE::Actor* actor, Puppet& p, const ActorState& s) {
    const RE::NiPoint3 cur = actor->GetPosition();
    const float off = dist2d(cur, s.pos);
    const bool teleported = (s.flags & ActorFlags::kTeleported) != 0;
    const MoveMode mode = moveMode_;
    // Walking needs the stand-in's 3D and AI to be up; asking an actor to walk before
    // that crashed the game in testing. Until then, place it exactly.
    const bool ready = actor->Get3D() != nullptr;
    const bool walk = ready && mode != MoveMode::Teleport;

    if (p.haveTarget) {
        const float jump = std::hypot(p.lastTarget.x - s.pos.x, p.lastTarget.y - s.pos.y);
        if (jump > 400.f)
            LOG_D(Move, "step: avatar {} target jumped {:.0f} units (teleport flag {}, stand-in {:.0f} away)",
                      s.id, jump, teleported, off);
    }
    p.lastTarget = s.pos;
    p.haveTarget = true;
    if (!p.loggedMove && ready) {
        LOG_D(Move, "step: first {} move for avatar {}",
                  mode == MoveMode::Follow ? "follow" : mode == MoveMode::Path ? "path" : "exact", s.id);
        p.loggedMove = true;
    }
    // Walking stand-ins get more room before they jump: a jump looks like vanishing.
    const float snap = walk ? kFollowSnapDistance : kSnapDistance;
    if (!walk || teleported || off > snap) {
        // Exact placement. Keep the game's own height unless it is far off, so the
        // stand-in sits on the ground instead of fighting the terrain.
        float z = cur.z;
        if (std::abs(s.pos.z - cur.z) > kHeightSlack || teleported || off > snap) z = s.pos.z;
        if (walk) {
            ++diag::counters().snaps;
            LOG_I(Move, "snapped avatar {}'s stand-in to its player ({:.1f} m off, teleport flag {})", s.id, off / 70.f,
                  teleported);
        }
        actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, z), true);
        actor->SetHeading(s.yaw);
        p.followTicks = 1000;  // re-aim at once after a jump
        p.following = false;   // and re-issue the follow package from the new spot
        if (!walk) return;
    }
    const float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);

    if (mode == MoveMode::Follow) {
        // The game keeps the stand-in at an offset from *our* character, walking or running
        // there with its own locomotion. We re-aim that offset several times a second.
        if (p.followRefused && ++p.followRetry < 5 * kTickRate) {
            actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, std::abs(s.pos.z - cur.z) > kHeightSlack ? s.pos.z : cur.z),
                               true);
            actor->SetHeading(s.yaw);
            return;
        }
        auto* me = RE::PlayerCharacter::GetSingleton();
        if (!me || ++p.followTicks < 6) return;
        p.followTicks = 0;
        const RE::NiPoint3 mine = me->GetPosition();
        const float myYaw = me->data.angle.z;
        // Lead a little, so it doesn't trail behind a moving player.
        const float tx = s.pos.x + s.vel.x * 0.2f - mine.x;
        const float ty = s.pos.y + s.vel.y * 0.2f - mine.y;
        // Into our local frame: heading 0 = north (+y), clockwise.
        const float fwdX = std::sin(myYaw), fwdY = std::cos(myYaw);
        const float ox = tx * fwdY - ty * fwdX;   // right
        const float oy = tx * fwdX + ty * fwdY;   // forward
        float angle = (s.yaw - myYaw) * 57.29578f;
        while (angle > 180.f) angle -= 360.f;
        while (angle < -180.f) angle += 360.f;
        // Never ask it to stand inside or against our own character: keep at least
        // kMinFollowGap between the two, pushing the spot outward along the same line.
        float ox2 = ox, oy2 = oy;
        const float gap = std::sqrt(ox * ox + oy * oy);
        if (gap < kMinFollowGap) {
            if (gap < 1.f) { ox2 = 0.f; oy2 = -kMinFollowGap; }
            else { ox2 = ox * kMinFollowGap / gap; oy2 = oy * kMinFollowGap / gap; }
        }
        // Farther than catchUp from the spot: run. Within follow: stand still.
        // Fallen behind (more than 3 m from its player): run to catch up.
        const float catchUp = (speed > 250.f || off > 300.f) ? 40.f : 250.f;
        // Follow mode works as it is (tested): keep re-aiming at the same pace, and log
        // what we ask for every two seconds so a later problem can be traced.
        p.sentAge += 6;
        if (p.sentAge >= 2 * kTickRate) {
            p.sentAge = 0;
            LOG_D(Move, "step: KeepOffsetFromActor avatar {} offset ({:.0f}, {:.0f}) angle {:.0f} catchUp {:.0f}, "
                      "stand-in {:.0f} from its player, {:.0f} from us",
                      s.id, ox2, oy2, angle, catchUp, off, std::hypot(cur.x - mine.x, cur.y - mine.y));
        }
        // Actor.KeepOffsetFromActor(Actor arTarget, float afOffsetX, afOffsetY, afOffsetZ,
        //   afOffsetAngleX, afOffsetAngleY, afOffsetAngleZ, afCatchUpRadius, afFollowRadius)
        if (!keepOffsetFromActor(actor, me, ox2, oy2, angle, catchUp, 15.0f)) {
            if (!p.followRefused) {
                LOG_W(Move, "avatar {}'s stand-in can't walk (Papyrus refused KeepOffsetFromActor); placing it exactly "
                            "and animating it from its player's data until that works",
                      s.id);
                // With its AI running, the game resets Speed every frame on a stand-in
                // that isn't walking by itself (retest 3), so the copied values never show.
                if (slideAiOff_ && !p.aiOff) {
                    p.aiOff = fire(actor, "EnableAI", false, false);
                    LOG_I(Anim, "avatar {}'s stand-in: AI {} for sliding", s.id, p.aiOff ? "off" : "could NOT be turned off");
                }
            }
            p.followRefused = true;
            p.followRetry = 0;
            p.following = false;
            return;
        }
        if (p.followRefused) LOG_I(Move, "avatar {}'s stand-in walks again", s.id);
        if (p.aiOff && fire(actor, "EnableAI", true, false)) p.aiOff = false;
        p.followRefused = false;
        p.following = true;
        return;
    }

    // Path mode: the stand-in walks after a marker that runs slightly ahead of its player.
    if (!p.marker.get() && !p.markerFailed) {
        auto* markerForm = RE::TESForm::GetFormByID(kXMarker);
        auto* markerBase = markerForm ? markerForm->As<RE::TESBoundObject>() : nullptr;
        LOG_D(Move, "step: placing the path marker");
        p.marker = placeNative(markerBase, cur, 0.0f);
        p.markerPos = cur;
        if (!p.marker.get()) {
            p.markerFailed = true;
            LOG_W(Move, "could not place a path marker; this stand-in will slide");
        }
    }
    auto* marker = p.marker.get().get();
    if (!marker) {
        actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, cur.z), true);
        actor->SetHeading(s.yaw);
        return;
    }
    // Move the marker through Papyrus (which keeps its cell right), a few times a second.
    const RE::NiPoint3 lead(s.pos.x + s.vel.x * 0.35f, s.pos.y + s.vel.y * 0.35f, s.pos.z);
    if (++p.markerTicks >= 5) {
        const float dx = lead.x - p.markerPos.x, dy = lead.y - p.markerPos.y;
        if (dx * dx + dy * dy > 30.f * 30.f) {
            fire(marker, "SetPosition", lead.x, lead.y, lead.z);
            p.markerPos = lead;
        }
        p.markerTicks = 0;
    }

    ++p.pathTicks;
    const bool moving = speed > 20.f || off > kArriveDistance;
    if (moving && (!p.pathRunning || p.pathTicks > 5 * kTickRate)) {
        // Actor.PathToReference(ObjectReference aTarget, float afWalkRunPercent)
        float walkRun = std::clamp((speed - 100.f) / 250.f, 0.f, 1.f);
        if (off > 300.f) walkRun = 1.f;  // catch up
        CallbackPtr cb{new DoneCallback(s.id, p.generation, DoneCallback::Kind::Path)};
        if (callOn(actor, "PathToReference", cb, marker, walkRun)) {
            p.pathRunning = true;
            p.pathTicks = 0;
        }
    } else if (!moving && !p.pathRunning) {
        actor->SetHeading(s.yaw);  // standing: face where the player faces
    }
}

// Mirrors sneaking and a drawn weapon, and copies the player's graph variables when the
// stand-in is placed exactly (in Path mode its own movement drives Speed and Direction).
void Puppets::animate(RE::Actor* actor, Puppet& p, const ActorState& s) {
    if (animSync_) {
        // Placed exactly (teleport mode, no 3D yet, or walking refused): its own
        // movement doesn't drive Speed and Direction, so copy the player's.
        if (moveMode_ == MoveMode::Teleport || !actor->Get3D() || p.followRefused) {
            const auto floats = std::min<std::size_t>(s.animCount, animFloats_.size());
            for (std::size_t i = 0; i < floats; ++i) actor->SetGraphVariableFloat(animFloats_[i], s.anim[i]);
            p.animWrites += static_cast<int>(floats);
            // The walk cycle starts and stops on graph events, not on Speed alone.
            // Stop only after 0.3 s standing: locomotion flickers between 0 and 1 at
            // walking pace, and retest 4 saw start/stop sent every 30-60 ms.
            if (s.locomotion > 0) p.stillTicks = 0;
            else ++p.stillTicks;
            const int moving = (s.locomotion > 0 || (p.animMoving == 1 && p.stillTicks < 9)) ? 1 : 0;
            if (moving != p.animMoving && actor->Get3D()) {
                const auto& ev = moving ? animMoveStart_ : animMoveStop_;
                const bool ok = !ev.empty() && actor->NotifyAnimationGraphImpl(ev);
                if (p.eventLogs < 20) {
                    ++p.eventLogs;
                    LOG_D(Anim, "step: graph event {} on avatar {}'s stand-in: {}", ev.c_str(), s.id,
                          ok ? "taken" : "not taken");
                }
                p.animMoving = moving;
            }
        }
        for (std::size_t i = 0; i < animBools_.size(); ++i)
            actor->SetGraphVariableBool(animBools_[i], (s.animBools >> i) & 1u);
    }

    // Compare with what the stand-in is actually doing, and correct it, a second apart:
    // Papyrus only has StartSneaking, which toggles like the sneak key.
    if (p.sneakCooldown > 0) --p.sneakCooldown;
    const bool wantSneak = (s.flags & ActorFlags::kSneaking) != 0;
    // StartSneaking toggles. If the game doesn't report the change on this actor, toggling
    // again every second left it stuck half-crouched (a47ba4e test): two tries per change.
    if (static_cast<int>(wantSneak) != p.sneakWant) {
        p.sneakWant = wantSneak;
        p.sneakTries = 0;
    }
    if (wantSneak != actor->IsSneaking() && p.sneakCooldown == 0 && p.sneakTries < 2) {
        ++p.sneakTries;
        LOG_D(Anim, "step: StartSneaking (want {})", wantSneak);
        fire(actor, "StartSneaking");
        p.sneakCooldown = kTickRate;
    }
    if (p.weaponCooldown > 0) --p.weaponCooldown;
    const bool wantDrawn = (s.flags & ActorFlags::kWeaponDrawn) != 0;
    if (wantDrawn != actor->GetWeaponMagicDrawn() && p.weaponCooldown == 0) {
        LOG_D(Anim, "step: {}", wantDrawn ? "DrawWeapon" : "SheatheWeapon");
        fire(actor, wantDrawn ? "DrawWeapon" : "SheatheWeapon");
        p.weaponCooldown = kTickRate * 3 / 2;
    }
}

namespace {

// The engine's own equip, without Papyrus: gives the actor the item, then equips it at once.
bool nativeEquip(RE::Actor* a, std::uint32_t formId, bool equip) {
    auto* form = RE::TESForm::GetFormByID(formId);
    auto* obj = form ? form->As<RE::TESBoundObject>() : nullptr;
    auto* mgr = RE::ActorEquipManager::GetSingleton();
    if (!a || !obj || !mgr) return false;
    RE::BGSObjectInstance instance(obj, nullptr);
    if (!equip)
        return mgr->UnequipObject(a, &instance, 1, nullptr, 0, false, true, false, true, nullptr);
    a->AddObjectToContainer(obj, RE::BSTSmartPointer<RE::ExtraDataList>{}, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
    return mgr->EquipObject(a, instance, 0, 1, nullptr, false, true, false, true, false);
}

// Runs a native job and reports it done the same way a Papyrus call does, so the
// queue keeps its pacing.
bool runNative(RE::Actor* a, CallbackPtr cb, std::uint32_t formId, bool equip) {
    const bool ok = nativeEquip(a, formId, equip);
    if (ok && equip) ++diag::counters().gearApplied;
    if (ok) LOG_D(Gear, "native {} {:08X} on {:08X}: done", equip ? "equip" : "unequip", formId, a ? a->GetFormID() : 0u);
    else LOG_W(Gear, "native {} {:08X} on {:08X}: REFUSED by the game", equip ? "equip" : "unequip", formId,
               a ? a->GetFormID() : 0u);
    if (cb) (*cb)(RE::BSScript::Variable{});
    return true;
}

}  // namespace

// Queues the calls that turn what the stand-in wears into what its player wears.
void Puppets::applyGear(Puppet& p, RE::Actor* actor, const Equipment& gear) {
    auto has = [](const std::vector<EquippedItem>& list, const EquippedItem& it) {
        return std::find(list.begin(), list.end(), it) != list.end();
    };
    int removed = 0, added = 0;
    const auto firstJob = p.jobs.size();
    // First time: take off what the stand-in came with (the settler's outfit, its hat),
    // except what its player also wears.
    if (nativeGear_ && !p.strippedOutfit && actor) {
        p.strippedOutfit = true;
        for (const auto& own : looks::readEquipment(actor).items) {
            const bool keep = std::ranges::any_of(gear.items, [&](const EquippedItem& g) { return g.form == own.form; });
            if (keep) continue;
            const auto form = own.form;
            LOG_I(Gear, "taking off the stand-in's own {:08X}", form);
            // The engine's unequip refuses outfit items (86c11c3 test); Papyrus UnequipItem
            // with abPreventEquip also stops the outfit from putting them back on.
            p.jobs.push_back({std::format("UnequipItem {:08X} (own outfit)", form), [form](RE::Actor* a, CallbackPtr cb) {
                return callWithItem(a, "UnequipItem", cb, form, true, true);  // (Form, abPreventEquip, abSilent)
            }});
        }
    }
    for (const auto& old : p.wornItems) {
        if (has(gear.items, old)) continue;
        ++removed;
        const auto form = old.form;
        if (nativeGear_) {
            p.jobs.push_back({std::format("native unequip {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
                return runNative(a, cb, form, false);
            }});
            continue;
        }
        p.jobs.push_back({std::format("UnequipItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
            return callWithItem(a, "UnequipItem", cb, form, false, true);  // (Form, abPreventEquip, abSilent)
        }});
        p.jobs.push_back({std::format("RemoveItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
            return callWithItem(a, "RemoveItem", cb, form, 1, true, static_cast<RE::TESObjectREFR*>(nullptr));
        }});
    }
    for (const auto& item : gear.items) {
        if (has(p.wornItems, item)) continue;
        // Older senders may still list the Pip-Boy or non-playable items: skip them here too.
        auto* itemForm = RE::TESForm::GetFormByID(item.form);
        const auto* armor = itemForm ? itemForm->As<RE::TESObjectARMO>() : nullptr;
        const std::string_view name = itemForm ? RE::TESFullName::GetFullName(*itemForm) : std::string_view{};
        LOG_D(Gear, "gear {:08X} \"{}\" {} slots {:08X}, {} mods", item.form, name,
                  armor ? "armor" : (itemForm && itemForm->GetFormType() == RE::ENUM_FORM_ID::kWEAP ? "weapon" : "other"),
                  armor ? armor->bipedModelData.bipedObjectSlots : 0u, item.mods.size());
        if (!looks::canWearOnStandIn(itemForm)) {
            LOG_D(Gear, "skipping gear {:08X} (Pip-Boy, non-playable or unknown)", item.form);
            continue;
        }
        if (!armor && !syncWeapons_) {
            LOG_D(Gear, "skipping weapon {:08X} (sync_weapons = 0)", item.form);
            continue;
        }
        // Hair top, long hair, head (slots 30-32) and headband, eyes, beard, mouth (46-49).
        constexpr std::uint32_t kHeadSlots = 0x7u | 0xF0000u;
        if (armor && !gearHead_ && (armor->bipedModelData.bipedObjectSlots & kHeadSlots)) {
            LOG_D(Gear, "skipping gear {:08X} (covers the head or face; gear_head = 0)", item.form);
            continue;
        }
        if (std::ranges::find(gearSkip_, item.form) != gearSkip_.end()) {
            LOG_D(Gear, "skipping gear {:08X} (gear_skip)", item.form);
            continue;
        }
        if (gearLimit_ > 0 && added >= gearLimit_) {
            LOG_D(Gear, "skipping gear {:08X} (gear_limit {})", item.form, gearLimit_);
            continue;
        }
        ++added;
        const auto form = item.form;
        if (nativeGear_) {
            p.jobs.push_back({std::format("native equip {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
                return runNative(a, cb, form, true);
            }});
            continue;
        }
        const bool withMods = syncMods_ && !item.mods.empty();
        // EquipItem gives the item to the actor first if it doesn't have one, so a separate
        // AddItem is only needed when mods must be attached to the item before it goes on.
        if (withMods)
            p.jobs.push_back({std::format("AddItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
                return callWithItem(a, "AddItem", cb, form, 1, true);  // (Form, aiCount, abSilent)
            }});
        if (withMods)
            for (const auto modId : item.mods) {
                p.jobs.push_back({std::format("AttachModToInventoryItem {:08X} {:08X}", form, modId),
                                  [form, modId](RE::Actor* a, CallbackPtr cb) {
                                      auto* modForm = RE::TESForm::GetFormByID(modId);
                                      auto* mod = modForm ? modForm->As<RE::BGSMod::Attachment::Mod>() : nullptr;
                                      if (!mod) return false;
                                      return callWithItem(a, "AttachModToInventoryItem", cb, form, mod);
                                  }});
            }
        p.jobs.push_back({std::format("EquipItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
            return callWithItem(a, "EquipItem", cb, form, true, true);  // (Form, abPreventRemoval, abSilent)
        }});
    }
    p.wornItems = gear.items;
    if (gearHidden_ && p.jobs.size() > firstJob) {
        // Hidden while it changes: the game builds the body once, with everything on.
        p.jobs.insert(p.jobs.begin() + static_cast<std::ptrdiff_t>(firstJob),
                      Job{"Disable (gear change)", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Disable", cb, false); }});
        p.jobs.push_back({"Enable (gear change)", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Enable", cb, false); }});
    }
    if (removed || added) LOG_I(Gear, "gear change: {} off, {} on ({} queued calls)", removed, added, p.jobs.size());
}

void Puppets::pumpJobs(NetId id, Puppet& p) {
    if (p.jobRunning) return;
    if (p.jobGap > 0) {  // one call at a time, half a second apart, so each one's effect lands alone
        --p.jobGap;
        return;
    }
    auto ref = p.handle.get();
    auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
    while (actor && !p.jobs.empty()) {
        auto job = std::move(p.jobs.front());
        p.jobs.pop_front();
        CallbackPtr cb{new DoneCallback(id, p.generation, DoneCallback::Kind::Job)};
        LOG_D(Papyrus, "step: {} on avatar {}'s stand-in ({} left)", job.what, id, p.jobs.size());
        if (job.run(actor, cb)) {
            if (job.what.starts_with("Enable")) {  // body rebuilt: check and describe it again
                p.checked3D = false;
                p.aliveTicks = 0;
            }
            p.jobRunning = true;
            p.jobGap = kTickRate / 2;
            return;
        }
        // Not dispatched (unknown form, missing handle): skip it and try the next.
    }
}

void Puppets::onJobDone(NetId id, std::uint32_t generation) {
    auto it = puppets_.find(id);
    if (it == puppets_.end() || it->second.generation != generation) return;
    it->second.jobRunning = false;
    LOG_D(Papyrus, "step: call done on avatar {}'s stand-in", id);
    // The next call waits out the gap in the next ticks.
}

void Puppets::onPathDone(NetId id, std::uint32_t generation) {
    auto it = puppets_.find(id);
    if (it == puppets_.end() || it->second.generation != generation) return;
    it->second.pathRunning = false;
}

void Puppets::remove(Puppet& p) {
    ++p.generation;  // ignore callbacks for the old one
    if (auto ref = p.handle.get()) {
        ++diag::counters().despawns;
        LOG_I(Spawn, "removing stand-in {:08X} ('{}')", ref->GetFormID(), p.name);
        if (p.following) fire(ref.get(), "ClearKeepOffsetFromActor");
        p.following = false;
        fire(ref.get(), "Disable");
        fire(ref.get(), "Delete");
    }
    if (auto marker = p.marker.get()) fire(marker.get(), "Delete");
    p.marker = {};
    p.jobs.clear();
    p.jobRunning = false;
    p.pathRunning = false;
}

// Desync log: a stand-in that stays far from where its player is.
void Puppets::trackDrift(RE::Actor* actor, Puppet& p, const ActorState& s) {
    const auto pos = actor->GetPosition();
    const float meters = std::hypot(pos.x - s.pos.x, pos.y - s.pos.y) / 70.f;
    if (meters > driftWarnMeters_) {
        ++p.driftTicks;
        p.driftMax = std::max(p.driftMax, meters);
        // Over the threshold for a second: warn, then again every 10 s while it lasts.
        if (p.driftTicks == kTickRate || (p.driftTicks > kTickRate && p.driftTicks % (10 * kTickRate) == 0)) {
            ++diag::counters().driftWarnings;
            LOG_W(Sync, "avatar {}'s stand-in is {:.1f} m from its player for {:.1f} s (at ({:.0f}, {:.0f}), player "
                        "at ({:.0f}, {:.0f}); following {}, 3D {}, sit/sleep {}, knock {})",
                  s.id, meters, static_cast<float>(p.driftTicks) / kTickRate, pos.x, pos.y, s.pos.x, s.pos.y,
                  p.following, actor->Get3D() != nullptr, static_cast<int>(actor->DoGetSitSleepState()),
                  static_cast<int>(actor->knockState));
        }
    } else if (p.driftTicks > 0) {
        if (p.driftTicks >= kTickRate)
            LOG_I(Sync, "avatar {}'s stand-in back in sync after {:.1f} s (worst {:.1f} m)", s.id,
                  static_cast<float>(p.driftTicks) / kTickRate, p.driftMax);
        p.driftTicks = 0;
        p.driftMax = 0.f;
    }
}

void Puppets::clear() {
    for (auto& [id, p] : puppets_) remove(p);
    puppets_.clear();
    std::scoped_lock lock(debugMtx_);
    debugLines_.clear();
}

}  // namespace wp::plugin

namespace wp::plugin {

std::vector<std::string> Puppets::debugLines() const {
    std::scoped_lock lock(debugMtx_);
    return debugLines_;
}

}  // namespace wp::plugin
