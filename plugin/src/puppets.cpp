#include "puppets.h"
#include "aggro.h"
#include "diag.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <type_traits>
#include <cctype>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "actions.h"
#include "wp/anim_filter.h"
#include "anim_drive.h"
#include "anim_events.h"
#include "anim_spy.h"
#include "crash_log.h"
#include "furniture.h"
#include "intro_skip.h"
#include "looks.h"
#include "main_thread.h"
#include "rtti_peek.h"

// CommonLibF4 declares this destructor but does not define it; subclassing the
// callback functor needs a definition.
RE::BSScript::IStackCallbackFunctor::~IStackCallbackFunctor() = default;

namespace wp::plugin {
namespace {

using CallbackPtr = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>;

// Both defined further down, next to Puppets::sync.
std::string posture(RE::Actor* actor);
void straighten(RE::Actor* actor, int& logs);

constexpr std::uint32_t kXMarker = 0x0000003B;
constexpr float kSnapDistance = 600.0f;    // farther than this: jump instead of walking
constexpr float kHeightSlack = 150.0f;     // teleport mode keeps the game's own height within this
constexpr float kFollowSnapDistance = 1500.0f;  // walking modes: jump only when this far behind
constexpr float kMinFollowGap = 100.0f;  // follow mode never aims closer than this to us
constexpr float kArriveDistance = 80.0f;   // closer than this and not moving: stand still
constexpr int   kSuitClimbSeconds = 14;    // a stand-in climbing into power armor is given this long
constexpr float kSuitWalkedMeters = 3.0f;  // its player this far from the frame: in the suit and walking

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

// A callback that does nothing: a refused call is tried once more with one attached
// (cheap, and it rules the callback out when reading a refusal in the log).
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
    for (auto* t = type.get(); t; t = t->parentTypeInfo.get()) {
        const auto* funcs = t->GetMemberFuncIter();
        for (std::uint32_t i = 0; i < t->GetNumMemberFuncs(); ++i) {
            const auto& f = funcs[i].func;
            if (!f || _stricmp(f->GetName().c_str(), fnName) != 0) continue;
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

// The names of the shapes in a stand-in's head (the node the game builds the face in).
void faceShapes(RE::NiAVObject* obj, std::vector<std::string>& out, bool inFace, int depth) {
    if (!obj || depth > 64 || out.size() >= 32) return;
    const char* name = obj->GetName().c_str();
    if (!inFace && name && std::string_view(name).find("FaceGenNiNode") != std::string_view::npos) inFace = true;
    if (inFace && obj->IsGeometry()) out.emplace_back(name ? name : "");
    if (auto* node = obj->IsNode())
        for (auto& child : node->children) faceShapes(child.get(), out, inFace, depth + 1);
}

// A head part and the extra parts that come with it (lashes, hairlines, neck), by name.
void partNames(const RE::BGSHeadPart* p, std::vector<std::string>& out, int depth) {
    if (!p || depth > 4 || out.size() >= 128) return;
    if (const char* id = p->formEditorID.c_str(); id && *id) out.emplace_back(id);
    for (auto* extra : p->extraParts) partNames(extra, out, depth + 1);
}

// Shapes anywhere on a body that are head parts (named after one) but not parts of this
// character: what is left of another head. They are hidden, the body is not touched
// otherwise. Returns how many were hidden; `seen` lists them with the node they hang in.
int hideForeignHeadShapes(RE::NiAVObject* obj, const std::vector<std::string>& own, bool hide, std::string& seen,
                          int depth) {
    if (!obj || depth > 64) return 0;
    int n = 0;
    if (obj->IsGeometry() && !obj->GetAppCulled()) {
        const char* name = obj->GetName().c_str();
        bool ours = false;
        if (name)
            for (const auto& o : own)
                if (o == name) ours = true;
        if (name && *name && !ours && RE::TESForm::GetFormByEditorID<RE::BGSHeadPart>(obj->GetName())) {
            if (seen.size() < 600) {
                if (!seen.empty()) seen += ", ";
                seen += name;
                const char* in = obj->parent ? obj->parent->GetName().c_str() : nullptr;
                seen += std::format(" (in {})", in && *in ? in : "?");
            }
            if (hide) obj->SetAppCulled(true);
            ++n;
        }
    }
    if (auto* node = obj->IsNode())
        for (auto& child : node->children) n += hideForeignHeadShapes(child.get(), own, hide, seen, depth + 1);
    return n;
}

// The head part a base NPC's head is built on (type face, not an extra part).
const RE::BGSHeadPart* facePart(const RE::TESNPC* npc) {
    if (!npc) return nullptr;
    for (auto* p : npc->GetHeadParts())
        if (p && p->type.get() == RE::BGSHeadPart::HeadPartType::kFace && !p->IsExtraPart()) return p;
    return nullptr;
}

// What the stand-in is doing, for tracking down poses we didn't ask for (sitting, kneeling).
void logState(RE::Actor* actor, const ActorState& s, int animWrites, bool following, int eventsPlayed,
              int eventsRefused) {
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
    // Posture, next to our own character's for comparison (the "leaning forward" reports).
    LOG_D(Sync, "posture avatar {}: {}; our own character: {}", s.id, posture(actor), posture(RE::PlayerCharacter::GetSingleton()));
    const auto d = anim_drive::stats(actor);
    LOG_D(Anim, "anim drive avatar {}: hooked {}, {} graph updates, {} of its channels go through our hook, {} channel values "
                "replaced, first value sent {:.1f}, wrote {:.1f}, graph has {:.1f} after its update ({}), player loco {}, "
                "speed {:.0f}, events played {} / refused {}",
          s.id, d.hooked, d.preUpdates, d.channels, d.channelWrites, s.animCount > 0 ? s.anim[0] : 0.f, d.wrote,
          d.readBack, d.readOk ? "read ok" : "not read", s.locomotion, std::hypot(s.vel.x, s.vel.y), eventsPlayed,
          eventsRefused);
    LOG_D(Anim, "anim values avatar {}: {}", s.id, anim_drive::describe(actor));
    LOG_D(Anim, "stand-in state avatar {}: {}; the game's own weapon calls refused {}, events refused {}", s.id,
          anim_spy::actorState(actor), d.blockedDraws, d.blockedEvents);
}

float dist2d(const RE::NiPoint3& a, const Vec3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

}  // namespace

bool ensureScriptObject(const RE::TESForm* form, std::uint32_t typeId) { return ensureBound(form, typeId); }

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
    weaponDrawNative_ = s.weaponDraw != "papyrus";
    actionReplay_ = s.actionReplay;
    anim_spy::setEnabled(s.animSpy);
    gaitVars_.clear();
    for (const auto& n : s.gaitVars) gaitVars_.emplace_back(n.c_str());
    for (std::size_t i = 0; i < 4; ++i)
        if (i < s.gaitValues.size()) gaitValues_[i] = s.gaitValues[i];
    anim_drive::configureGuard(s.standinGuard);
    gaitMovingVar_ = s.gaitMovingVar.c_str();
    gaitWalkEvents_.clear();
    gaitJogEvents_.clear();
    gaitRunEvents_.clear();
    for (const auto& n : s.gaitWalkEvents) gaitWalkEvents_.emplace_back(n.c_str());
    for (const auto& n : s.gaitJogEvents) gaitJogEvents_.emplace_back(n.c_str());
    for (const auto& n : s.gaitRunEvents) gaitRunEvents_.emplace_back(n.c_str());
    customBase_ = s.puppetCustomBase;
    standinPlugin_ = s.standinPlugin;
    syncLooks_ = s.syncLooks;
    syncGear_ = s.syncGear;
    syncMods_ = s.syncMods;
    standinCleanup_ = s.standinCleanup;
    standinVulnerable_ = s.standinVulnerable;
    standinTeammate_ = s.standinTeammate;
    standinSilent_ = s.standinSilent;
    eventRetry_.clear();
    for (auto name : s.animEventRetry) {
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!name.empty()) eventRetry_.push_back(std::move(name));
    }
    jumpWatch_ = s.jumpWatch;
    friendlyFire_ = s.friendlyFire;
    fixSlowRun_ = s.fixSlowRun;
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
    headCheck_ = s.standinHeadCheck;
    ownHeadFix_ = s.ownHeadFix;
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
        // The records stand-ins are placed from, so a left-over one (kept by a save made
        // during an earlier session) can be told from the game's own people.
        std::vector<std::uint32_t> bases;
        for (std::uint32_t slot = 0; slot < 4; ++slot)
            for (const std::uint32_t first : {0x800u, 0x810u})
                if (auto* npc = dh->LookupForm<RE::TESNPC>(first + slot, "WastelandParty.esl")) bases.push_back(npc->GetFormID());
        anim_drive::setStandInBases(bases);
        if (standinCleanup_ && !bases.empty()) anim_drive::hookEarly();
    }
    // Fallout 4 has no KeepOffsetFromActor (it is a Skyrim function; the game's Actor
    // script doesn't define it), so "follow" never walked: it always meant sliding.
    // Path mode walks with PathToReference, which Fallout 4 has; follow now means path.
    // Exact is the default: the stand-in is placed where its player is every frame and
    // animated from its player's own animation values (anim_drive). Path mode (walking
    // after a marker) lagged behind in the two-PC test and is only kept for comparison.
    moveMode_ = s.moveMode == "path" ? MoveMode::Path : MoveMode::Teleport;
    nativeSpawn_ = s.spawnMethod == "engine";
    templateFromPlayer_ = s.standinTemplate != "puppet_base";
    lookParts_ = s.lookParts;
    animFloats_.clear();
    animBools_.clear();
    std::vector<anim_drive::Var> vars;
    for (const auto& n : s.animFloats)
        if (animFloats_.size() < static_cast<std::size_t>(kMaxAnimFloats)) {
            vars.push_back(anim_drive::parseVar(n));
            animFloats_.push_back(vars.back().name);
        }
    for (const auto& n : s.animBools)
        if (animBools_.size() < 32) animBools_.emplace_back(n.c_str());
    anim_drive::configure(std::move(vars), animBools_);
    anim_events::configure(s.animSync && s.animEvents, s.animEventSkip);
    static bool framed = false;
    if (!framed) {
        framed = true;
        main_thread::everyFrame([] { Puppets::get().frame(); });
    }
}

void Puppets::playEvent(NetId avatar, const std::string& name) {
    const auto it = puppets_.find(avatar);
    if (it == puppets_.end() || it->second.pending) return;
    auto& p = it->second;
    auto ref = p.handle.get();
    auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
    if (!actor || !actor->Get3D()) return;
    // While the game takes the stand-in into or out of power armor, its player's events
    // stay off it. Dec 22 test: the stand-in had started its climb into the frame when a
    // replayed 'g_archetypeBaseStateStartInstant' put its graph back to standing 4 s in;
    // it stood there, a step into the frame, and was never in the suit.
    if (p.suitStage == 1 || p.suitStage == 2 || p.suitStage == 4) {
        ++p.eventsRefused;
        static std::unordered_set<std::string> kept;
        if (kept.size() < 100 && kept.insert(name).second)
            LOG_I(Anim, "animation event '{}' on avatar {}'s stand-in: not played (it is getting into or out of power armor)",
                  name, avatar);
        return;
    }
    // First as a game action, when the event stands for one (sprint, draw, attack,
    // reload ...): the game then picks the animation that fits the stand-in's own state
    // and weapon. Otherwise, or when the game refuses the action, as the plain event.
    bool taken = false;
    const char* how = "NOT taken";
    std::optional<actions::Id> action;
    if (actionReplay_) action = actions::forEvent(name);
    if (action) {
        // Its player's own draw or put-away: the guard follows it now, not when the next
        // snapshots say so. Retest 12: the game put the weapon away again 24 ms after a
        // replayed draw, because the snapshots still said "away".
        if (*action == actions::Id::Draw || *action == actions::Id::Sheath) {
            p.weaponEventWant = *action == actions::Id::Draw ? 1 : 0;
            p.weaponHold = 2 * kTickRate;
            anim_drive::setWeaponWant(actor, p.weaponEventWant == 1);
        }
        taken = actions::perform(actor, *action);
        if (taken) how = "played as a game action";
        // Sprint and the weapon also arrive as state with every snapshot. The event is
        // ahead of the snapshots, so the state check stands back for a moment.
        if (*action == actions::Id::SprintStart || *action == actions::Id::SprintStop) {
            p.sprintOn = *action == actions::Id::SprintStart ? 1 : 0;
            p.sprintHold = kTickRate;
        } else if (*action == actions::Id::Draw || *action == actions::Id::Sheath) {
            p.weaponHold = 2 * kTickRate;
        }
    }
    // Sneak start/stop are plain events (they work as such); the state check waits for
    // the snapshots to catch up instead of undoing them (retest 11).
    if (_stricmp(name.c_str(), "sneakStart") == 0 || _stricmp(name.c_str(), "sneakStop") == 0) {
        p.sneakHold = kTickRate;
        p.sneakWant = _stricmp(name.c_str(), "sneakStart") == 0 ? 1 : 0;
        p.sneakTries = 0;
        anim_drive::setWants(actor, p.weaponHold > 0 ? p.weaponEventWant == 1 : p.weaponWant == 1, p.sprintOn == 1,
                             p.sneakWant == 1);
    }
    // Sitting down, lying down, getting up, paired animations are not sent as a bare
    // event: they only work on an actor the game has prepared (wp/anim_filter.h), and
    // crashed the game on an NPC in the Dec 21 test. A player's chair, bed or workbench
    // is the furniture sync's job, which puts the stand-in into it through the game.
    const bool held = !taken && animEventNeedsGameSetup(name);
    if (held) how = "not played (needs the game's own furniture or pairing set-up)";
    if (!taken && !held) {
        anim_spy::Origin origin("our replay of its player's event");
        taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(name.c_str()));
        if (taken) how = "played as a plain event";
    }
    // A soft landing has no animation of its own on a stand-in (Dec 22 log: 'jumpLandSoft'
    // not taken, 'jumpLand' played): it lands the plain way, or it would hang in the fall.
    if (!taken && !held && _stricmp(name.c_str(), "jumpLandSoft") == 0) {
        anim_spy::Origin origin("our replay of its player's event");
        taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString("jumpLand"));
        if (taken) how = "played as 'jumpLand'";
    }
    // Jumps: what its player last did, for the watch that keeps the stand-in's own
    // animation in step (watchJump), and a newer jump event ends the tries for older ones.
    {
        std::string low = name;
        std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool up = low == "jumpstart" || low == "jumpfall";
        const bool down = low.starts_with("jumpland");
        if (up || down) {
            p.airWant = up ? 1 : 0;
            p.airSince = 0;
            p.airOff = 0;
            p.airFixes = 0;
            std::erase_if(p.retries, [](const Puppet::Retry& r) { return r.name.starts_with("jump") || r.name.starts_with("Jump"); });
        }
        // Refused while the stand-in was busy: tried again for the next half second.
        if (!taken && !held && std::find(eventRetry_.begin(), eventRetry_.end(), low) != eventRetry_.end() &&
            p.retries.size() < 4) {
            std::erase_if(p.retries, [&](const Puppet::Retry& r) { return _stricmp(r.name.c_str(), name.c_str()) == 0; });
            p.retries.push_back({name, 6, 4});
        }
    }
    if (taken) ++p.eventsPlayed;
    else ++p.eventsRefused;
    // The player's own start/stop of moving arrived as an event: remember it, so the
    // start/stop we derive from its speed isn't sent on top.
    if (!animMoveStart_.empty() && _stricmp(name.c_str(), animMoveStart_.c_str()) == 0) {
        p.animMoving = 1;
        p.stillTicks = 0;
    } else if (!animMoveStop_.empty() && _stricmp(name.c_str(), animMoveStop_.c_str()) == 0) {
        p.animMoving = 0;
    }
    // Each distinct name and outcome once per session, so the log stays readable.
    static std::unordered_set<std::string> logged;
    if (logged.size() < 400 && logged.insert(name + "|" + how).second)
        LOG_I(Anim, "animation event '{}' on avatar {}'s stand-in: {}", name, avatar, how);
}

// Events the stand-in refused a moment ago (INI anim_event_retry): each is given again
// every few ticks until the animation takes it or half a second has gone by. A reload or
// a jump that came while the last shot's animation still ran is then seen a little late
// instead of never.
void Puppets::retryEvents(RE::Actor* actor, Puppet& p, NetId id) {
    if (p.retries.empty() || !actor->Get3D()) return;
    if (p.suitStage == 1 || p.suitStage == 2 || p.suitStage == 4) {
        p.retries.clear();
        return;
    }
    for (auto it = p.retries.begin(); it != p.retries.end();) {
        if (--it->wait > 0) {
            ++it;
            continue;
        }
        bool taken = false;
        if (actionReplay_)
            if (const auto action = actions::forEvent(it->name)) taken = actions::perform(actor, *action);
        if (!taken) {
            anim_spy::Origin origin("our replay of its player's event");
            taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(it->name.c_str()));
        }
        --it->triesLeft;
        if (taken || it->triesLeft <= 0) {
            static int logs = 0;
            if (logs++ < 60)
                LOG_I(Anim, "animation event '{}' on avatar {}'s stand-in, refused at first: {}", it->name, id,
                      taken ? std::format("taken on try {} after it", 6 - it->triesLeft) : std::string("given up after 6 more tries"));
            if (taken) ++p.eventsPlayed;
            it = p.retries.erase(it);
        } else {
            it->wait = 5;
            ++it;
        }
    }
}

// Keeps the stand-in's jump in step with its player's. The events (JumpStart, jumpFall,
// jumpLand) are replayed as they come, but one that is lost or refused leaves the stand-in
// hanging in its fall pose on the ground, or running through the air. Its own animation
// says which it is in ('CurrentJumpState', 0 = on the ground); when that disagrees with
// what its player last did for a third of a second, the missing event is given again.
void Puppets::watchJump(RE::Actor* actor, Puppet& p, NetId id) {
    if (!jumpWatch_ || p.airWant < 0 || !actor->Get3D()) return;
    if (++p.airSince > 4 * kTickRate) {  // long over: nothing more to hold it to
        p.airWant = -1;
        return;
    }
    static const RE::BSFixedString var("CurrentJumpState");
    std::int32_t state = 0;
    if (!actor->GetGraphVariableImplInt(var, state)) return;
    const bool inAir = state != 0;
    if (inAir == (p.airWant == 1)) {
        p.airOff = 0;
        return;
    }
    // In the air on our side while its player has landed is always wrong. On the ground
    // while its player is in the air is only put right early in the jump: a short hop is
    // over before the event would show.
    if (p.airWant == 1 && p.airSince > kTickRate) return;
    if (++p.airOff < kTickRate / 3 || p.airFixes >= 4) return;
    p.airOff = 0;
    ++p.airFixes;
    const char* event = p.airWant == 1 ? "jumpFall" : "jumpLand";
    anim_spy::Origin origin("our jump watch");
    const bool taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(event));
    static int logs = 0;
    if (logs++ < 60)
        LOG_I(Anim, "jump watch: avatar {}'s stand-in is {} (jump state {}) while its player {}: '{}' given again, {}", id,
              inAir ? "in the air" : "on the ground", state, p.airWant == 1 ? "is in the air" : "has landed", event,
              taken ? "taken" : "NOT taken");
}

// Tells the stand-in's own animation which gait to use. An NPC's walk, jog and run are
// not picked from Speed alone (retest 8: Speed 500, still walking): its animation keeps
// a gait state, which the game sets when its own AI moves the NPC. A stand-in is moved
// by us, so we set it. Which names and numbers the game uses is recorded from real NPCs
// (anim_spy); until that is read, these are the INI's best guesses.
constexpr int kGaitRetries = 8;  // about 1.3 s of tries

void Puppets::applyGait(RE::Actor* actor, Puppet& p, NetId id, int gait) {
    std::vector<anim_drive::Local> locals;
    if (gait > 0)
        for (const auto& var : gaitVars_) locals.push_back({var, gaitValues_[std::clamp(gait, 1, 4) - 1]});
    if (!gaitMovingVar_.empty()) locals.push_back({gaitMovingVar_, gait > 0 ? 1 : 0});
    anim_drive::setLocals(actor, std::move(locals));
    std::string tried;
    // Walk, jog or run changed (sprint counts as run here: it has its own action): try
    // the gait's events, in order, until one is taken. These are the names the game
    // itself sends its NPCs ("Walk" was recorded in retest 10, "Run" was accepted).
    const auto cls = [](int g) { return g <= 0 ? 0 : (std::min)(g, 3); };
    const int before = cls(p.gait), now = cls(gait);
    bool anyTaken = false;
    if (now != 0 && now != before) {
        anim_spy::Origin origin(now == 1 ? "our walk gait" : now == 2 ? "our jog gait" : "our run gait");
        for (const auto& ev : now == 1 ? gaitWalkEvents_ : now == 2 ? gaitJogEvents_ : gaitRunEvents_) {
            const bool ok = actor->NotifyAnimationGraphImpl(ev);
            tried += std::format("{} {}, ", ev.c_str(), ok ? "taken" : "not taken");
            if (ok) {
                anyTaken = true;
                break;
            }
        }
    }
    // Sneaking, from standing into a gait: none of the gait events is taken in a crouch,
    // so the move start is what gets the feet going.
    if (before == 0 && now != 0 && !anyTaken && actor->IsSneaking() && !animMoveStart_.empty()) {
        anim_spy::Origin origin("our move start/stop");
        const bool ok = actor->NotifyAnimationGraphImpl(animMoveStart_);
        tried += std::format("{} {}, ", animMoveStart_.c_str(), ok ? "taken" : "not taken");
    }
    // None of the gait's events was taken (Dec 20 test: the stand-in slid along without
    // its run animation): the graph was busy, most often in a draw, put-away or weapon
    // change. Tried again a few times instead of being given up until the next change.
    const bool retry = now != 0 && now != before && !anyTaken && p.gaitRetry < kGaitRetries;
    if (retry) {
        ++p.gaitRetry;
        p.gaitRetryWait = kTickRate / 6;
    } else {
        p.gaitRetry = 0;
    }
    if (p.gaitLogs < 60 || (retry && p.gaitRetry == kGaitRetries)) {
        ++p.gaitLogs;
        static const char* const kNames[] = {"standing", "walk", "jog", "run", "sprint"};
        LOG_D(Anim, "gait of avatar {}'s stand-in: {} -> {}; events: {}; {}", id, kNames[std::clamp(p.gait, 0, 4)],
              kNames[std::clamp(gait, 0, 4)], tried.empty() ? "none sent" : tried, anim_spy::actorState(actor));
        if (retry) LOG_D(Anim, "gait of avatar {}'s stand-in: no event taken; trying again (try {} of {})", id, p.gaitRetry,
                         kGaitRetries);
    }
    if (retry) {
        // Keep the old gait so the next tick tries again, but the graph values follow now.
        return;
    }
    p.gait = gait;
}

// Sprint as the game does it: the sprint action, which the game answers with the right
// animation for what the stand-in holds. The plain event is the fallback.
void Puppets::setSprint(RE::Actor* actor, Puppet& p, NetId id, bool on, const char* why) {
    bool ok = actions::perform(actor, on ? actions::Id::SprintStart : actions::Id::SprintStop);
    const char* how = "game action";
    if (!ok) {
        anim_spy::Origin origin("our sprint event");
        ok = actor->NotifyAnimationGraphImpl(RE::BSFixedString(on ? "sprintStart" : "sprintStop"));
        how = "plain event";
    }
    if (p.gaitLogs < 40) {
        ++p.gaitLogs;
        LOG_D(Anim, "sprint {} on avatar {}'s stand-in ({}): {} {}", on ? "start" : "stop", id, why, how,
              ok ? "accepted" : "REFUSED");
    }
    p.sprintOn = on ? 1 : 0;
}

// Every rendered frame: stand-ins in exact mode are placed where their player is now,
// carrying the last network sample forward with its velocity (samples come 30 times a
// second, frames more often).
void Puppets::resetPlayerAnimSoon() { playerResetAsked_ = true; }

void Puppets::checkOwnHeadSoon() { ownHeadAsked_ = true; }

// Our own character as our own screen draws it. The other players get our look from the
// base record (sex, head parts, sliders) and build a fresh head from it; our own head was
// built once, by the game, and is only built again when something asks. Dec 21 test: a
// female character made at the mirror and sent on by the intro skip looked right on the
// other player's screen while its own player still saw the wrong head, with the record
// (as both logs show) holding the right, female parts all along. The mirror edits the
// record, and the skip jumps over whatever the intro does afterwards to bring the body on
// screen in step with it. So: say what the head is built from, and have the game build
// body and head again from the record when that isn't our own face, or when asked to.
// The test after that (f73e513): the female character now showed "both faces at once".
// So the rebuild does build the right head, and the head from before the mirror's change
// stays on the body next to it. Its shapes carry their head parts' names, which are not
// parts of ours: those are hidden, now and again once the rebuilt body is there.
bool Puppets::checkOwnHead(const char* why, bool always) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    const auto* npc = player ? player->GetNPC() : nullptr;
    auto* obj = player ? player->Get3D(false) : nullptr;  // the third-person body, also in first person
    if (!npc || !obj) {
        LOG_I(Looks, "own head ({}): our character has no body to look at yet", why);
        return false;
    }
    std::vector<std::string> shapes;
    faceShapes(obj, shapes, false, 0);
    const auto* face = facePart(npc);
    const char* want = face ? face->formEditorID.c_str() : nullptr;
    bool found = false;
    std::string list;
    for (const auto& n : shapes) {
        if (want && *want && n == want) found = true;
        if (!list.empty()) list += ", ";
        list += n;
    }
    const bool wrong = !found && want && *want && !shapes.empty();
    LOG_I(Looks, "own head ({}): our character is {}, {} shapes [{}]; its face part {}{}", why,
          npc->IsFemale() ? "female" : "male", shapes.size(), list, looks::describeHeadPart(face),
          found ? " is there" : shapes.empty() ? "; no head shapes found" : " is NOT among them");
    // What is left of another head (the one from before the mirror changed sex or face).
    {
        std::vector<std::string> own;
        for (auto* p : npc->GetHeadParts()) partNames(p, own, 0);
        std::string seen;
        const bool hide = ownHeadFix_ > 0 && !own.empty() && found;  // only next to a head of our own
        const int n = hideForeignHeadShapes(obj, own, hide, seen, 0);
        if (n)
            LOG_W(Looks, "own head ({}): {} shapes on our body are head parts of another head, not ours: [{}]; {}", why, n,
                  seen, hide ? "hidden" : "left alone");
        else
            LOG_I(Looks, "own head ({}): no shapes of another head on our body", why);
    }
    if (ownHeadFix_ <= 0 || !(wrong || (always && ownHeadFix_ >= 2))) return false;
    if (ownHeadRebuilds_ >= 3) {
        LOG_W(Looks, "own head ({}): rebuilt {} times already since the game started; left alone", why, ownHeadRebuilds_);
        return false;
    }
    ++ownHeadRebuilds_;
    LOG_I(Looks, "own head ({}): rebuilding our character's body and head from its record ({})", why,
          wrong ? "the head is built from other parts" : "own_head_fix = 2");
    player->Reset3D(true, 0, true, 0);
    // Looked at twice: soon, so a second head is not on show for long, and once more in
    // case the game took its time building the body.
    ownHeadRecheckAt_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    ownHeadRechecks_ = 2;
    return true;
}

void Puppets::frame() {
    // A character made by skipping the intro keeps the pre-war casual walk in its save:
    // with the weapon away it only jogs (about 115 to 155) and can't sprint. The reset
    // used to wait until that showed for two seconds of running straight ahead, which
    // never happened in third person (retest 13: ten seconds stuck at 115). Now every
    // loaded save gets the reset up front; the watcher in coop_service stays as a backup.
    if (playerResetAsked_.exchange(false)) {
        playerResetDue_ = true;
        playerResetAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    }
    if (playerResetDue_ && fixSlowRun_ && std::chrono::steady_clock::now() >= playerResetAt_) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player && player->parentCell && player->Get3D()) {
            playerResetDue_ = false;
            const bool sent = resetAnimArchetype(player);
            LOG_I(Core, "slow run: our character's animation set reset after loading the save: {}",
                  sent ? "call sent" : "call REFUSED");
        } else {
            playerResetAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    }
    // Our own head: looked at five seconds after a load, and once more after a rebuild.
    if (ownHeadAsked_.exchange(false)) ownHeadCheckAt_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    if (ownHeadCheckAt_ != std::chrono::steady_clock::time_point{} || ownHeadRecheckAt_ != std::chrono::steady_clock::time_point{}) {
        const auto t = std::chrono::steady_clock::now();
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        const bool there = player && player->parentCell && player->Get3D(false) && !(ui && ui->GetMenuOpen("LoadingMenu"));
        if (ownHeadCheckAt_ != std::chrono::steady_clock::time_point{} && t >= ownHeadCheckAt_) {
            if (there) {
                ownHeadCheckAt_ = {};
                checkOwnHead("game loaded", false);
            } else {
                ownHeadCheckAt_ = t + std::chrono::seconds(1);
            }
        } else if (ownHeadRecheckAt_ != std::chrono::steady_clock::time_point{} && t >= ownHeadRecheckAt_) {
            if (there) {
                const bool again = --ownHeadRechecks_ > 0;
                ownHeadRecheckAt_ = again ? t + std::chrono::seconds(4) : std::chrono::steady_clock::time_point{};
                // Describes it and hides what is left of another head; rebuilds only if
                // the head is still built from other parts (which sets the times anew).
                checkOwnHead(again ? "after the rebuild" : "after the rebuild, second look", false);
            } else {
                ownHeadRecheckAt_ = t + std::chrono::seconds(1);
            }
        }
    }
    sweepStrays();
    if (moveMode_ != MoveMode::Teleport) return;
    const auto now = std::chrono::steady_clock::now();
    for (auto& [id, p] : puppets_) {
        if (!p.haveFrameTarget || p.pending || p.seatRef || now < p.fallUntil) continue;
        auto ref = p.handle.get();
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (!actor || actor->IsDisabled()) continue;
        const float dt = std::min(std::chrono::duration<float>(now - p.frameTargetAt).count(), 0.1f);
        const auto& s = p.frameTarget;
        actor->SetPosition(RE::NiPoint3(s.pos.x + s.vel.x * dt, s.pos.y + s.vel.y * dt, s.pos.z + s.vel.z * dt), true);
        actor->SetHeading(s.yaw);
        straighten(actor, p.tiltLogs);
    }
}

// About once a second: removes stand-ins nobody drives. A stand-in is saved with the
// game like any other reference, so the exit save or a quicksave made during a session
// brings it back on the next load, standing where it was ("an old host player that is
// stuck", retest 12). The animation hooks report every actor that was placed from a
// stand-in record and isn't driven; here the ones that belong to this session's players
// are left alone and the rest are disabled and deleted.
void Puppets::sweepStrays() {
    if (!standinCleanup_) return;
    using namespace std::chrono_literals;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastSweep_ < 1s) return;
    lastSweep_ = now;
    const auto seen = anim_drive::takeStrays();
    for (auto it = strays_.begin(); it != strays_.end();)
        it = now - it->second.lastSeen > 30s ? strays_.erase(it) : std::next(it);
    if (seen.empty()) return;
    // A stand-in that was just placed is in the world before we are told which reference
    // it is: while one is on its way, nothing counts as left over.
    const bool placing = std::ranges::any_of(puppets_, [](const auto& kv) { return kv.second.pending; });
    for (const auto id : seen) {
        auto& st = strays_[id];
        if (st.firstSeen == std::chrono::steady_clock::time_point{} || placing) st.firstSeen = now;
        st.lastSeen = now;
        if (placing) continue;
        const bool ours = std::ranges::any_of(puppets_, [id](const auto& kv) {
            const auto ref = kv.second.handle.get();
            return ref && ref->GetFormID() == id;
        });
        if (ours) {
            st.firstSeen = now;  // this session's own stand-in, between being placed and being driven
            continue;
        }
        if (now - st.firstSeen < 3s || st.tries >= 3 || now < st.nextTry) continue;
        auto* form = RE::TESForm::GetFormByID(id);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        const auto base = anim_drive::standInBaseOf(actor);
        if (!actor || !base || actor->IsDisabled()) continue;
        ++st.tries;
        st.nextTry = now + 5s;
        ++strayRemovals_;
        const auto pos = actor->GetPosition();
        LOG_I(Spawn, "removing a left-over stand-in {:08X} (placed from {:08X}) at ({:.0f}, {:.0f}, {:.0f}): no player of "
                     "this session is behind it, a save made during an earlier session kept it; try {} ({} removed so far)",
              id, base, pos.x, pos.y, pos.z, st.tries, strayRemovals_);
        fire(actor, "Disable", false);
        fire(actor, "Delete");
        if (st.tries == 3) LOG_W(Spawn, "left-over stand-in {:08X} is still there after 3 tries; leaving it", id);
    }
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
            LOG_I(Spawn, "stand-in {:08X} arrived for avatar {}, who left or was placed again meanwhile; removing it",
                  ref->GetFormID(), id);
            fire(ref, "Disable", false);  // every argument must be given (see remove)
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
    p.headRebuilt = false;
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
    p.vulnerableSet = false;
    fire(actor, "SetGhost", true);
    fire(actor, "IgnoreFriendlyHits", true);
    // One of the party: a hit from a player doesn't turn it hostile, and the players' allies
    // (Codsworth, companions, settlers) leave it alone. Second Steam test: the host punched
    // a guest's stand-in, it turned on the host, Codsworth attacked it, and the guest died.
    if (standinTeammate_) fire(actor, "SetPlayerTeammate", true, false, false);
    fire(actor, "BlockActivation", true, true);  // no talk, trade, recruit or pickpocket prompt
    // Never an NPC of its own (Nick's rule; fifth Steam test: a stand-in yelled combat lines
    // while its player was shooting). Unaggressive and helping nobody, so its AI has no
    // reason to join a fight, and a voice that no line in the game is written for (the
    // stand-in records carry it since this build; the log says which voice the game uses).
    if (standinSilent_) {
        auto* avs = RE::ActorValue::GetSingleton();
        if (avs && avs->aggression) actor->SetActorValue(*avs->aggression, 0.f);
        if (avs && avs->assistance) actor->SetActorValue(*avs->assistance, 0.f);
        const auto* npc = actor->GetNPC();
        const void* voice = npc ? static_cast<const void*>(npc->voiceType) : nullptr;
        std::uint32_t voiceId = 0;  // TESForm::formID, read through a guarded copy (the class itself isn't in our headers)
        if (voice) rtti::copyBytes(static_cast<const unsigned char*>(voice) + 0x14, &voiceId, sizeof(voiceId));
        const bool ours = voiceId >= 0xFE000000u && (voiceId & 0xFFF) == 0x820;
        LOG_I(Spawn, "stand-in {:08X}: set unaggressive, helps nobody; its voice is {} ({})", actor->GetFormID(),
              voice ? std::format("{:08X}", voiceId) : std::string("NONE on the record"),
              ours ? "the mod's silent voice"
                   : "NOT the mod's silent voice: WastelandParty.esl is from an older build, so it may speak");
    }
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

namespace {

// A stand-in is an NPC to the game and must stand as upright as its player's character.
// Its reference can carry a tilt (it is placed at our own character and takes over its
// angles, and a player's up/down angle is where the camera looks): taken off here.
void straighten(RE::Actor* actor, int& logs) {
    auto& a = actor->data.angle;
    if (std::fabs(a.x) < 0.001f && std::fabs(a.y) < 0.001f) return;
    if (logs < 5) {
        ++logs;
        LOG_I(Move, "stand-in {:08X} was tilted (reference angles x {:.2f}, y {:.2f} radians); straightened",
              actor->GetFormID(), a.x, a.y);
    }
    a.x = 0.f;
    a.y = 0.f;
}

// How a body stands, for the "leaning forward" reports: how far the rendered body's root
// is tipped from upright, and how far its head is in front of its pelvis.
std::string posture(RE::Actor* actor) {
    auto* root = actor ? actor->Get3D() : nullptr;
    if (!root) return "no 3D";
    const float up = std::clamp(root->world.rotate[2].z, -1.f, 1.f);
    std::string out = std::format("reference angles x {:.2f} y {:.2f}, body root tipped {:.0f} degrees", actor->data.angle.x,
                                  actor->data.angle.y, std::acos(up) * 57.29578f);
    static const RE::BSFixedString kHead{"HEAD"}, kPelvis{"Pelvis"};
    auto* head = root->GetObjectByName(kHead);
    auto* pelvis = root->GetObjectByName(kPelvis);
    if (head && pelvis) {
        const float yaw = actor->data.angle.z;
        const auto d = head->world.translate - pelvis->world.translate;
        out += std::format(", head {:.0f} units in front of the pelvis and {:.0f} above it", d.x * std::sin(yaw) + d.y * std::cos(yaw), d.z);
    } else {
        out += std::format(", bones {}{}not found", head ? "" : "HEAD ", pelvis ? "" : "Pelvis ");
    }
    return out;
}

// How many cells out from our own cell the game keeps the outdoors loaded (uGridsToLoad 5
// = two cells each way). 0 = could not tell.
int loadedCellReach() {
    static int reach = -1;
    if (reach < 0) {
        auto* s = RE::GetINISetting("uGridsToLoad:General");
        const int grids = s ? s->GetInt() : 5;
        reach = grids >= 3 && grids <= 31 ? (grids - 1) / 2 : 2;
    }
    return reach;
}

// Outdoor cells are squares of 4096 units; how many of them two spots are apart (the
// larger of east-west and north-south).
int cellsApart(float ax, float ay, float bx, float by) {
    constexpr float kCell = 4096.f;
    const int dx = static_cast<int>(std::floor(ax / kCell)) - static_cast<int>(std::floor(bx / kCell));
    const int dy = static_cast<int>(std::floor(ay / kCell)) - static_cast<int>(std::floor(by / kCell));
    return (std::max)(std::abs(dx), std::abs(dy));
}

}  // namespace

std::uint32_t areaOf(const RE::TESObjectREFR* ref) {
    auto* cell = ref ? ref->parentCell : nullptr;
    if (!cell) return 0;
    if (cell->IsInterior()) return cell->GetFormID();
    return cell->worldSpace ? cell->worldSpace->GetFormID() : 0u;
}

void Puppets::sync(const std::vector<RemoteView>& remotes) {
    // At the main menu or on a loading screen there is no world to place stand-ins in.
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const std::uint32_t ourArea = areaOf(player);
    const bool outdoors = !player->parentCell->IsInterior();
    const auto ourPos = player->GetPosition();

    std::unordered_set<NetId> seen;
    for (const auto& view : remotes) {
        const auto& s = view.state;
        seen.insert(s.id);
        auto& p = puppets_[s.id];
        p.name = view.name;
        p.owner = view.owner;
        // Coordinates only mean something inside one area (a cellar has its own): a player
        // who is somewhere else has no stand-in here, and gets a new one when we are in
        // the same area again (third Steam test: in and out of the Sanctuary cellar).
        if (view.area && ourArea && view.area != ourArea) {
            if (!p.away) {
                p.away = true;
                LOG_I(Spawn, "avatar {} ('{}') is in another area (theirs {:08X}, ours {:08X}): no stand-in here until we are "
                             "in the same one",
                      s.id, p.name, view.area, ourArea);
                remove(p);
                p.handle = {};
                p.pending = false;
                p.attempts = 0;
                p.cooldown = 0;
            }
            p.seatUse = 0;
            p.suitUse = 0;
            p.suitTheirs = 0;
            continue;
        }
        if (p.away) {
            p.away = false;
            p.attempts = 0;
            p.cooldown = 0;
            LOG_I(Spawn, "avatar {} ('{}') is in our area again ({:08X}): placing its stand-in here", s.id, p.name, ourArea);
        }
        // Outdoors the game only keeps the cells around us loaded. A stand-in moved to a spot
        // outside them ends up in no cell, or in a cell that is not loaded, where the game
        // stops running it: its numbers follow its player but its body never moves again
        // (Dec 22 test: one player gave up in Concord, respawned in Sanctuary, ran back and
        // stayed invisible; five stand-ins were placed and lost on the way, the last one
        // stuck in the unloaded cell it was put into). So a player too far away to be
        // loaded here has no stand-in, and gets one when they are back in reach.
        if (const int cells = outdoors ? cellsApart(s.pos.x, s.pos.y, ourPos.x, ourPos.y) : 0; cells > loadedCellReach()) {
            p.nearTicks = 0;
            if (!p.far) {
                p.far = true;
                LOG_I(Spawn, "avatar {} ('{}') is {} cells from us ({:.0f} m), outside what our game has loaded ({} cells): "
                             "no stand-in here until they are back in reach",
                      s.id, p.name, cells, std::hypot(s.pos.x - ourPos.x, s.pos.y - ourPos.y) / 70.f, loadedCellReach());
                remove(p);
                p.handle = {};
                p.pending = false;
                p.attempts = 0;
                p.cooldown = 0;
            }
            p.seatUse = 0;
            p.suitUse = 0;
            p.suitTheirs = 0;
            continue;
        }
        if (p.far) {
            // Half a second in reach first: the cell they walk into is still being loaded
            // when they cross its edge.
            if (++p.nearTicks < kTickRate / 2) continue;
            p.far = false;
            p.nearTicks = 0;
            p.attempts = 0;
            p.cooldown = 0;
            LOG_I(Spawn, "avatar {} ('{}') is back in reach ({:.0f} m from us): placing its stand-in here", s.id, p.name,
                  std::hypot(s.pos.x - ourPos.x, s.pos.y - ourPos.y) / 70.f);
        }
        // Our copy of the power armor frame its player is in or getting into: its stand-in
        // gets into it, and nobody else here can (furniture.h).
        const bool inSuit = (s.flags & ActorFlags::kPowerArmor) && s.furniture && furniture::powerArmorOn();
        if (inSuit) {
            // Once found it is kept: the frame is gone from the world while the stand-in wears it.
            if (p.suitTheirs != s.furniture || !p.suitUse) {
                auto* ours = furniture::findSuit(s.furniture, s.furnitureBase, s.pos);
                // Both players got into the same suit at once: ours stays ours here.
                if (ours && ours->GetFormID() == furniture::ownSuitId()) {
                    if (p.suitMissing != s.furniture)
                        LOG_W(Sync, "power armor: avatar {} ('{}') is in {:08X}, the suit our own character is in here; "
                                    "its stand-in stays out of it",
                              s.id, p.name, ours->GetFormID());
                    ours = nullptr;
                    p.suitMissing = s.furniture;
                }
                p.suitUse = ours ? ours->GetFormID() : 0;
                p.suitTheirs = s.furniture;
                if (!ours && p.suitMissing != s.furniture) {
                    p.suitMissing = s.furniture;
                    LOG_W(Sync, "power armor: avatar {} ('{}') is in {:08X} (record {:08X}), which our game doesn't have "
                                "near there: its stand-in stays out of power armor",
                          s.id, p.name, s.furniture, s.furnitureBase);
                }
            }
        } else {
            p.suitUse = 0;
            p.suitTheirs = 0;
            p.suitMissing = 0;
        }
        // Our copy of the furniture its player is using: kept off-limits here (furniture_lock),
        // and its stand-in is put into it (sync_furniture).
        if (s.flags & ActorFlags::kPowerArmor) {
            p.seatUse = 0;  // a suit is never sat in (also with sync_power_armor = 0 here)
        } else {
            auto* ours = (s.furniture && (furniture::syncOn() || furniture::lockOn()))
                             ? furniture::findOurs(s.furniture, s.furnitureBase, s.pos)
                             : nullptr;
            p.seatUse = ours ? ours->GetFormID() : 0;
            if (s.furniture && !ours && p.seatMissing != s.furniture) {
                p.seatMissing = s.furniture;
                LOG_W(Sync, "furniture: avatar {} ('{}') uses {:08X} (record {:08X}), which our game doesn't have loaded "
                            "near there: its stand-in stays standing and nothing is blocked",
                      s.id, p.name, s.furniture, s.furnitureBase);
            }
            if (!s.furniture) p.seatMissing = 0;
        }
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
        // The stand-in itself was left behind in another area (we went through a door
        // without it): a second of that and it is placed again, here.
        if (const auto its = areaOf(actor); its && ourArea && its != ourArea) {
            if (++p.wrongAreaTicks >= kTickRate) {
                LOG_I(Spawn, "stand-in {:08X} of avatar {} is in area {:08X}, we are in {:08X}: placing it again here",
                      actor->GetFormID(), s.id, its, ourArea);
                remove(p);
                p.handle = {};
                p.attempts = 0;
                p.wrongAreaTicks = 0;
                continue;
            }
        } else {
            p.wrongAreaTicks = 0;
        }
        // The stand-in is in no cell at all: we went far away in one step without it (a
        // party wipe's respawn, fast travel) and the game unloaded where it stood. Its
        // numbers still follow its player, but it has no body and never gets one again
        // (Dec 21 test: both players invisible to each other after the wipe took them from
        // Concord to Sanctuary; "cell 00000000, 3D false" until the session ended). A
        // second of that and it is placed again, here.
        if (!actor->parentCell) {
            if (++p.lostTicks >= kTickRate) {
                LOG_I(Spawn, "stand-in {:08X} of avatar {} is in no cell (left behind when we moved far in one step, 3D {}): "
                             "placing it again here",
                      actor->GetFormID(), s.id, actor->Get3D() != nullptr);
                remove(p);
                p.handle = {};
                p.attempts = 0;
                p.lostTicks = 0;
                continue;
            }
        } else if (outdoors && !actor->parentCell->IsAttached()) {
            // In a cell, but one our game has not loaded: the game does not run it there
            // (no animation, the body stays where it was built). Two seconds of that, with
            // its player in reach, and it is placed again, here.
            if (++p.lostTicks >= 2 * kTickRate) {
                LOG_I(Spawn, "stand-in {:08X} of avatar {} is in cell {:08X}, which our game has not loaded (3D {}): "
                             "placing it again here",
                      actor->GetFormID(), s.id, actor->parentCell->GetFormID(), actor->Get3D() != nullptr);
                remove(p);
                p.handle = {};
                p.attempts = 0;
                p.lostTicks = 0;
                continue;
            }
        } else {
            p.lostTicks = 0;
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
            // Its head: built from its own parts, or something else the game had to hand
            // (Dec 21: a female character's stand-in wore the male default head)?
            if (obj && syncLooks_) {
                std::vector<std::string> shapes;
                faceShapes(obj, shapes, false, 0);
                const auto* face = facePart(npc);
                const char* want = face ? face->formEditorID.c_str() : nullptr;
                bool found = false;
                std::string list;
                for (const auto& n : shapes) {
                    if (want && *want && n == want) found = true;
                    if (!list.empty()) list += ", ";
                    list += n;
                }
                LOG_I(Spawn, "stand-in {:08X} head ({}): {} shapes [{}]; its face part {}{}", actor->GetFormID(),
                      npc && npc->IsFemale() ? "female" : "male", shapes.size(), list,
                      looks::describeHeadPart(face), found ? " is there" : " is NOT among them");
                if (headCheck_ && !found && want && *want && !shapes.empty() && !p.headRebuilt) {
                    p.headRebuilt = true;
                    LOG_W(Spawn, "stand-in {:08X} has a head built from other parts; rebuilding its 3D once",
                          actor->GetFormID());
                    actor->Reset3D(false, 0, true, 0);
                    p.checked3D = false;  // describe it again once rebuilt
                    p.aliveTicks = 0;
                    p.readyTicks = 0;
                }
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
            logState(actor, s, p.animWrites, p.following, p.eventsPlayed, p.eventsRefused);
            p.animWrites = 0;
        }
        // Getting into or out of power armor, then in furniture: the game places and animates it.
        // Knocked off its feet (combat_fx.h): the game's physics has it until its player is up again.
        const bool falling = std::chrono::steady_clock::now() < p.fallUntil;
        if (!falling && !suit(actor, p, s) && !seat(actor, p, s)) {
            trackDrift(actor, p, s);
            move(actor, p, s);
            straighten(actor, p.tiltLogs);
            animate(actor, p, s);
        }
        keepPeace(actor, p, s.id);
        if (standinVulnerable_ && measureDamage_.load(std::memory_order_relaxed)) trackDamage(actor, p, s.id);
        // Gear goes on only once the body has loaded and settled for two seconds: equipping
        // onto a stand-in whose 3D is still being built is the prime suspect in the gear crash.
        if (actor->Get3D()) ++p.readyTicks;
        else p.readyTicks = 0;
        // Not while it climbs into or out of a suit: the game is moving the suit's pieces then.
        const bool suitBusy = p.suitStage == 1 || p.suitStage == 2 || p.suitStage == 4;
        if (syncGear_ && !suitBusy && p.readyTicks >= 2 * kTickRate && view.gear && view.gear->revision != p.gearRevision) {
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
    {
        std::vector<furniture::User> users;
        for (const auto& [id, p] : puppets_) {
            if (!seen.contains(id)) continue;
            if (p.seatUse) users.push_back({id, p.seatUse, p.name});
            if (p.suitUse) users.push_back({id, p.suitUse, p.name});
        }
        furniture::setUsers(users);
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
                  mode == MoveMode::Path ? "path" : "exact", s.id);
        if (mode == MoveMode::Path) {
            static bool described = false;
            if (!described) {
                described = true;
                const auto sig = methodParams("Actor", "PathToReference");
                std::string text;
                if (sig)
                    for (const auto& mp : *sig) text += std::format("{}{} (type {})", text.empty() ? "" : ", ", mp.name, mp.rawType);
                LOG_I(Papyrus, "Actor.PathToReference: {}", sig ? std::format("{} parameters: {}", sig->size(), text)
                                                                 : std::string("NOT FOUND in the VM"));
            }
        }
        p.loggedMove = true;
    }
    // Walking stand-ins get more room before they jump: a jump looks like vanishing.
    const float snap = walk ? kFollowSnapDistance : kSnapDistance;
    if (!walk || teleported || off > snap) {
        // Exact placement. Keep the game's own height unless it is far off, so the
        // stand-in sits on the ground instead of fighting the terrain.
        float z = cur.z;
        if (std::abs(s.pos.z - cur.z) > kHeightSlack || teleported || off > snap) z = s.pos.z;
        if (mode == MoveMode::Teleport) {  // exact means exact, height included
            z = s.pos.z;
            p.frameTarget = s;
            p.frameTargetAt = std::chrono::steady_clock::now();
            p.haveFrameTarget = true;
        }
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
    // Move the marker a few times a second, natively: it is an editor marker with no
    // body, so its reference position is all PathToReference reads.
    const RE::NiPoint3 lead(s.pos.x + s.vel.x * 0.35f, s.pos.y + s.vel.y * 0.35f, s.pos.z);
    bool markerJumped = false;
    if (++p.markerTicks >= 5) {
        const float dx = lead.x - p.markerPos.x, dy = lead.y - p.markerPos.y;
        if (dx * dx + dy * dy > 30.f * 30.f) {
            markerJumped = dx * dx + dy * dy > 200.f * 200.f;
            marker->data.location.x = lead.x;
            marker->data.location.y = lead.y;
            marker->data.location.z = lead.z;
            if (auto* node = marker->Get3D()) node->local.translate = lead;
            p.markerPos = lead;
        }
        p.markerTicks = 0;
    }

    if (p.followRefused) {  // PathToReference refused: slide, animated from its player's data
        if (++p.followRetry < 5 * kTickRate) {
            actor->SetPosition(RE::NiPoint3(s.pos.x, s.pos.y, std::abs(s.pos.z - cur.z) > kHeightSlack ? s.pos.z : cur.z),
                               true);
            actor->SetHeading(s.yaw);
            return;
        }
        p.followRetry = 0;
    }

    ++p.pathTicks;
    const bool moving = speed > 20.f || off > kArriveDistance;
    // Re-issue when idle, every 2 s while walking (the path is planned when it starts),
    // and at once when the marker jumps.
    if (moving && (!p.pathRunning || p.pathTicks > 2 * kTickRate || markerJumped)) {
        // Actor.PathToReference(ObjectReference aTarget, float afSpeed): 0 walk .. 1 run.
        float walkRun = std::clamp((speed - 100.f) / 250.f, 0.f, 1.f);
        if (off > 300.f) walkRun = 1.f;  // catch up
        CallbackPtr cb{new DoneCallback(s.id, p.generation, DoneCallback::Kind::Path)};
        const bool ok = callOn(actor, "PathToReference", cb, static_cast<RE::TESObjectREFR*>(marker), walkRun);
        if (ok) {
            if (p.followRefused) LOG_I(Move, "avatar {}'s stand-in walks again", s.id);
            if (p.aiOff && fire(actor, "EnableAI", true, false)) p.aiOff = false;
            p.followRefused = false;
            p.pathRunning = true;
            p.pathTicks = 0;
            if (p.eventLogs < 5) {
                ++p.eventLogs;
                LOG_D(Move, "step: PathToReference avatar {} speed {:.2f}, stand-in {:.0f} from its player", s.id,
                      walkRun, off);
            }
        } else if (!p.followRefused) {
            LOG_W(Move, "avatar {}'s stand-in can't walk (PathToReference refused); sliding, animated from its "
                        "player's data, retrying every 5 s",
                  s.id);
            p.followRefused = true;
            p.followRetry = 0;
            if (slideAiOff_ && !p.aiOff) p.aiOff = fire(actor, "EnableAI", false, false);
        }
    } else if (!moving && !p.pathRunning) {
        actor->SetHeading(s.yaw);  // standing: face where the player faces
    }
}

// Mirrors sneaking and a drawn weapon, and copies the player's graph variables when the
// stand-in is placed exactly (in Path mode its own movement drives Speed and Direction).
void Puppets::animate(RE::Actor* actor, Puppet& p, const ActorState& s) {
    retryEvents(actor, p, s.id);
    watchJump(actor, p, s.id);
    if (animSync_) {
        // Placed exactly (teleport mode, no 3D yet, or walking refused): its own
        // movement doesn't drive Speed and Direction, so copy the player's.
        if (moveMode_ == MoveMode::Teleport || !actor->Get3D() || p.followRefused) {
            // The values go in right before the game updates this stand-in's graph
            // (anim_drive's hook). Until the hook reports calls, also write them here.
            anim_drive::drive(actor, s);
            p.driven = actor;
            const auto floats = std::min<std::size_t>(s.animCount, animFloats_.size());
            if (anim_drive::stats(actor).preUpdates == 0)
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
                anim_spy::Origin origin("our move start/stop");
                const bool ok = !ev.empty() && actor->NotifyAnimationGraphImpl(ev);
                if (p.eventLogs < 20) {
                    ++p.eventLogs;
                    LOG_D(Anim, "step: graph event {} on avatar {}'s stand-in: {}", ev.c_str(), s.id,
                          ok ? "taken" : "not taken");
                }
                p.animMoving = moving;
            }
            // Gait and sprint, once its player has held them for a tenth of a second
            // (the speed they are read from wobbles around the limits).
            // Walk, jog and run from its player's speed (80, 155 and 351 on Nick's
            // character), sprint from its player's own sprint flag.
            // A blink of "standing" in the middle of a run (under 0.3 s, the same wait as
            // for the stop event above) keeps the gait: dropping to the standing gait and
            // back restarts nothing while sneaking, where the gait events aren't taken,
            // and the feet then stayed still (retest 13).
            const float planar = std::hypot(s.vel.x, s.vel.y);
            const int gaitNow = s.locomotion == 0 ? (moving ? p.gaitWant : 0)
                                : s.locomotion >= 3 ? 4 : planar < 105.f ? 1 : planar < 250.f ? 2 : 3;
            if (gaitNow != p.gaitWant) {
                p.gaitWant = gaitNow;
                p.gaitTicks = 0;
                p.gaitRetry = 0;
                p.gaitRetryWait = 0;
            } else if (p.gaitTicks < 1000) {
                ++p.gaitTicks;
            }
            // Going into or out of a crouch while moving: the crouch animation starts
            // from its standing pose, so the move start is given again once it is in.
            const int sneakingNow = actor->IsSneaking() ? 1 : 0;
            if (sneakingNow != p.sneakSeen) {
                p.sneakSeen = sneakingNow;
                p.moveKick = 8;
            }
            if (p.moveKick > 0 && --p.moveKick == 0 && moving && actor->Get3D() && !animMoveStart_.empty()) {
                anim_spy::Origin origin("our move start/stop");
                const bool ok = actor->NotifyAnimationGraphImpl(animMoveStart_);
                if (p.eventLogs < 40) {
                    ++p.eventLogs;
                    LOG_D(Anim, "step: move start again on avatar {}'s stand-in after it {} sneaking: {}", s.id,
                          sneakingNow ? "started" : "stopped", ok ? "taken" : "not taken (already moving)");
                }
            }
            if (p.sprintHold > 0) --p.sprintHold;
            if (p.gaitRetryWait > 0) --p.gaitRetryWait;
            // A draw or put-away swaps the stand-in's whole animation set (fists, pistol,
            // rifle, nothing), and the new set starts from its own default gait: the Dec 20
            // test showed a running player whose stand-in didn't play the run. Once the
            // swap has played out, the current gait is given again.
            const int drawnNow = actor->GetWeaponMagicDrawn() ? 1 : 0;
            if (p.drawnSeen >= 0 && drawnNow != p.drawnSeen) p.gaitResendIn = kTickRate / 2;
            p.drawnSeen = drawnNow;
            if (p.gaitResendIn > 0 && --p.gaitResendIn == 0 && p.gait > 0 && p.gait == p.gaitWant) {
                if (p.gaitLogs < 60) {
                    ++p.gaitLogs;
                    LOG_D(Anim, "gait of avatar {}'s stand-in given again after its weapon was {}", s.id,
                          drawnNow ? "drawn" : "put away");
                }
                p.gait = 0;  // from standing, so the gait's events are sent
                p.gaitRetry = 0;
            }
            if (actor->Get3D() && p.gaitTicks >= 3) {
                if (p.gaitWant != p.gait && p.gaitRetryWait == 0) applyGait(actor, p, s.id, p.gaitWant);
                const int wantSprint = p.gaitWant == 4 ? 1 : 0;
                if (p.sprintOn < 0 && !wantSprint) p.sprintOn = 0;
                else if (actionReplay_ && p.sprintHold == 0 && wantSprint != p.sprintOn)
                    setSprint(actor, p, s.id, wantSprint != 0, "from its player's state");
            }
            anim_drive::setWants(actor,
                                 p.weaponHold > 0 ? p.weaponEventWant == 1 : (s.flags & ActorFlags::kWeaponDrawn) != 0,
                                 p.sprintOn == 1,
                                 p.sneakHold > 0 ? p.sneakWant == 1 : (s.flags & ActorFlags::kSneaking) != 0);
        }
        else {
            anim_drive::release(actor);
            p.driven = nullptr;
        }
        for (std::size_t i = 0; i < animBools_.size(); ++i)
            actor->SetGraphVariableBool(animBools_[i], (s.animBools >> i) & 1u);
    }

    // Sneaking: compared with what the stand-in is doing and corrected with the same
    // events its player's game uses ('sneakStart' / 'sneakStop', which the stand-in's
    // animation accepts). The script call StartSneaking only toggles, and in retest 11
    // it undid the event that had just arrived.
    if (p.sneakCooldown > 0) --p.sneakCooldown;
    if (p.sneakHold > 0) --p.sneakHold;
    const bool wantSneak = (s.flags & ActorFlags::kSneaking) != 0;
    if (p.sneakHold == 0 && static_cast<int>(wantSneak) != p.sneakWant) {
        p.sneakWant = wantSneak;
        p.sneakTries = 0;
    }
    if (p.sneakHold == 0 && p.sneakWant >= 0 && (p.sneakWant == 1) != actor->IsSneaking() && p.sneakCooldown == 0 &&
        p.sneakTries < 3 && actor->Get3D()) {
        ++p.sneakTries;
        bool ok = false;
        {
            anim_spy::Origin origin("our sneak correction");
            ok = actor->NotifyAnimationGraphImpl(RE::BSFixedString(p.sneakWant == 1 ? "sneakStart" : "sneakStop"));
        }
        LOG_D(Anim, "step: sneak {} on avatar {}'s stand-in (try {}): {}; {}", p.sneakWant == 1 ? "start" : "stop", s.id,
              p.sneakTries, ok ? "taken" : "not taken", anim_spy::actorState(actor));
        p.sneakCooldown = kTickRate;
    }
    if (p.weaponCooldown > 0) --p.weaponCooldown;
    if (p.weaponHold > 0) --p.weaponHold;
    const bool wantDrawn = (s.flags & ActorFlags::kWeaponDrawn) != 0;
    if (static_cast<int>(wantDrawn) != p.weaponWant) {
        p.weaponWant = wantDrawn;
        p.weaponTries = 0;
    }
    // A weapon put on while the stand-in has its weapon out: the hand can keep the old
    // animation set and show no gun (Dec 20 test: "running without a gun"). Once the gear
    // calls are done, the weapon is put away here and the lines below draw it again, the
    // way a player's own weapon swap plays.
    if (p.redrawWeapon && !p.jobRunning && p.jobs.empty() && p.weaponCooldown == 0 && p.weaponHold == 0 && actor->Get3D()) {
        p.redrawWeapon = false;
        if (wantDrawn && actor->GetWeaponMagicDrawn()) {
            const bool ok = actions::perform(actor, actions::Id::Sheath);
            LOG_I(Anim, "avatar {}'s stand-in got a new weapon while drawn: put away to draw it again ({}); {}", s.id,
                  ok ? "accepted" : "REFUSED", anim_spy::actorState(actor));
            p.weaponTries = 0;
            p.weaponCooldown = ok ? kTickRate / 2 : 0;
            return;
        }
    }
    if (wantDrawn != actor->GetWeaponMagicDrawn() && p.weaponCooldown == 0 && p.weaponHold == 0 && p.weaponTries < 6 &&
        actor->Get3D()) {
        ++p.weaponTries;
        // Three ways, in turn: the game's own draw/put-away action (what a key press
        // becomes), the actor's draw function, and the script call. Retests 8 and 9:
        // the last two ran but the stand-in never drew. The lines around each try say
        // what the game answered and what the stand-in's weapon state did.
        const int method = actionReplay_ ? (p.weaponTries - 1) % 3 : (weaponDrawNative_ && p.weaponTries % 3 != 0 ? 1 : 2);
        static const char* const kMethods[] = {"game action", "the actor's own draw", "script"};
        bool accepted = true;
        if (method == 0) {
            accepted = actions::perform(actor, wantDrawn ? actions::Id::Draw : actions::Id::Sheath);
        } else if (method == 1) {
            anim_spy::Origin origin("our draw call");
            actor->DrawWeaponMagicHands(wantDrawn);
        } else {
            fire(actor, wantDrawn ? "DrawWeapon" : "SheatheWeapon");
        }
        LOG_D(Anim, "step: {} ({}, try {}) on avatar {}'s stand-in: {}; right after: {}",
              wantDrawn ? "draw weapon" : "put weapon away", kMethods[method], p.weaponTries, s.id,
              method == 0 ? (accepted ? "accepted" : "REFUSED") : "called", anim_spy::actorState(actor));
        p.weaponCooldown = accepted ? kTickRate * 2 : kTickRate / 2;
        p.weaponChecked = false;
    } else if (!p.weaponChecked && p.weaponCooldown == 0) {
        p.weaponChecked = true;
        LOG_D(Anim, "avatar {}'s stand-in weapon drawn: {} (its player: {}), after {} tries; {}", s.id,
              actor->GetWeaponMagicDrawn(), wantDrawn, p.weaponTries, anim_spy::actorState(actor));
    }
}

namespace {

// True when the actor carries at least one of the item.
bool hasItem(RE::Actor* a, std::uint32_t formId) {
    auto* inv = a ? a->inventoryList : nullptr;
    if (!inv) return false;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data)
        if (item.object && item.object->GetFormID() == formId && item.stackData.get()) return true;
    return false;
}

// The engine's own equip, without Papyrus: gives the actor the item (unless `add` is
// false), then equips it at once.
bool nativeEquip(RE::Actor* a, std::uint32_t formId, bool equip, bool add = true) {
    auto* form = RE::TESForm::GetFormByID(formId);
    auto* obj = form ? form->As<RE::TESBoundObject>() : nullptr;
    auto* mgr = RE::ActorEquipManager::GetSingleton();
    if (!a || !obj || !mgr) return false;
    RE::BGSObjectInstance instance(obj, nullptr);
    if (!equip)
        return mgr->UnequipObject(a, &instance, 1, nullptr, 0, false, true, false, true, nullptr);
    if (add) a->AddObjectToContainer(obj, RE::BSTSmartPointer<RE::ExtraDataList>{}, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
    return mgr->EquipObject(a, instance, 0, 1, nullptr, false, true, false, true, false);
}

// A weapon with its player's own parts (receiver, barrel, grip ...), the engine's way.
// Without them the stand-in holds the record's default build, which for a pipe gun is not
// what its player holds: the fifth Steam test's single-shot pipe pistol sounded like burst
// fire on the other PC. The stand-in's copies of the weapon are taken away, a fresh one
// is added, each part is attached to it with the game's own "change the parts of this
// inventory item" step, and it is equipped as that built weapon.
bool modsKnown() {
    static const bool known = [] {
        const auto write = RE::ID::BGSInventoryList::FindAndWriteStackDataForItem;
        const auto data = RE::ID::BGSInventoryItem::GetInstanceData;
        const auto table = RE::VTABLE::BGSInventoryItem__ModifyModDataFunctor[0];
        const bool ok = crash_log::knowsId(write.id()) && rtti::inGameImage(write.address()) && crash_log::knowsId(data.id()) &&
                        rtti::inGameImage(data.address()) && crash_log::knowsId(table.id()) && rtti::inGameImage(table.address());
        if (!ok)
            LOG_W(Gear, "the Address Library lacks what attaching weapon parts needs (ids {}, {}, {}); weapons keep their "
                        "default parts",
                  write.id(), data.id(), table.id());
        return ok;
    }();
    return known;
}

bool nativeEquipModded(RE::Actor* a, std::uint32_t formId, const std::vector<std::uint32_t>& mods) {
    auto* form = RE::TESForm::GetFormByID(formId);
    auto* obj = form ? form->As<RE::TESBoundObject>() : nullptr;
    auto* mgr = RE::ActorEquipManager::GetSingleton();
    if (!a || !obj || !mgr || !modsKnown()) return false;
    // Start from none of it, so "the first stack" is the one we add.
    if (hasItem(a, formId)) intro_skip::runConsole(std::format("\"{:08X}\".removeitem {:08X} 99", a->GetFormID(), formId));
    a->AddObjectToContainer(obj, RE::BSTSmartPointer<RE::ExtraDataList>{}, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
    if (!a->inventoryList) return false;
    int attached = 0, refused = 0;
    std::string names;
    for (const auto modId : mods) {
        auto* modForm = RE::TESForm::GetFormByID(modId);
        auto* mod = modForm ? modForm->As<RE::BGSMod::Attachment::Mod>() : nullptr;
        if (!mod) {
            ++refused;
            continue;
        }
        bool ok = false;
        RE::BGSInventoryItem::CheckStackIDFunctor first(0);
        RE::BGSInventoryItem::ModifyModDataFunctor write(mod, 0, true, &ok);
        a->FindAndWriteStackDataForInventoryItem(obj, first, write);
        (ok ? attached : refused) += 1;
        const auto name = RE::TESFullName::GetFullName(*modForm);
        names += std::format("{}{:08X}{}{}", names.empty() ? "" : ", ", modId, name.empty() ? "" : " ", name);
    }
    // The built weapon's own data (single shot or automatic, its sounds) goes with the equip.
    RE::TBO_InstanceData* built = nullptr;
    {
        RE::BSAutoReadLock lock(a->inventoryList->rwLock);
        for (auto& item : a->inventoryList->data)
            if (item.object == obj && item.stackData.get()) {
                built = item.GetInstanceData(0);
                break;
            }
    }
    RE::BGSObjectInstance instance(obj, built);
    const bool ok = mgr->EquipObject(a, instance, 0, 1, nullptr, false, true, false, true, false);
    LOG_I(Gear, "weapon {:08X} on stand-in {:08X}: {} of {} parts attached ({} refused): {}; the built weapon's data {}; equip {}",
          formId, a->GetFormID(), attached, mods.size(), refused, names.empty() ? std::string("none") : names,
          built ? "found" : "NOT found (it may behave like the default build)", ok ? "done" : "REFUSED");
    return ok;
}

// Runs a native job and reports it done the same way a Papyrus call does, so the
// queue keeps its pacing.
bool runNative(RE::Actor* a, CallbackPtr cb, std::uint32_t formId, bool equip) {
    anim_spy::Origin origin("our gear change");  // a weapon swap's own put-away must pass the guard
    const bool ok = nativeEquip(a, formId, equip);
    if (ok && equip) ++diag::counters().gearApplied;
    if (ok) LOG_D(Gear, "native {} {:08X} on {:08X}: done", equip ? "equip" : "unequip", formId, a ? a->GetFormID() : 0u);
    else LOG_W(Gear, "native {} {:08X} on {:08X}: REFUSED by the game", equip ? "equip" : "unequip", formId,
               a ? a->GetFormID() : 0u);
    if (cb) (*cb)(RE::BSScript::Variable{});
    return true;
}

// The last step of a gear change: says what the stand-in really has on, item by item,
// and puts on again, the engine's way, what didn't go on. For a weapon the line carries
// the stand-in's state: "gun state" other than 0 while drawn means a gun is in its hand
// (retest 12: it stayed 0, the stand-in had bare fists and a shot became a punch).
void checkGear(RE::Actor* a, const std::vector<EquippedItem>& wanted) {
    if (!a) return;
    const auto worn = looks::readEquipment(a);
    for (const auto& w : wanted) {
        auto* form = RE::TESForm::GetFormByID(w.form);
        const bool weapon = form && form->GetFormType() == RE::ENUM_FORM_ID::kWEAP;
        const auto it = std::ranges::find_if(worn.items, [&](const EquippedItem& e) { return e.form == w.form; });
        if (it != worn.items.end()) {
            if (weapon)
                LOG_I(Gear, "gear check: weapon {:08X} is on stand-in {:08X} with {} mods (its player's has {}); {}", w.form,
                      a->GetFormID(), it->mods.size(), w.mods.size(), anim_spy::actorState(a));
            else LOG_D(Gear, "gear check: {:08X} is on stand-in {:08X}", w.form, a->GetFormID());
            continue;
        }
        anim_spy::Origin origin("our gear change");
        const bool carried = hasItem(a, w.form);
        const bool ok = nativeEquip(a, w.form, true, !carried);
        LOG_W(Gear, "gear check: {} {:08X} was NOT on stand-in {:08X} ({}); put on again the engine's way: {}; {}",
              weapon ? "weapon" : "item", w.form, a->GetFormID(), carried ? "carried, not equipped" : "not even carried",
              ok ? "done" : "REFUSED by the game", anim_spy::actorState(a));
    }
}

}  // namespace

// Another actor (a guest's copy of one of the host's) is given and equips this item, built
// with these parts when it has any (as a stand-in's weapon).
bool equipItemLike(RE::Actor* a, const EquippedItem& item) {
    if (!a) return false;
    anim_spy::Origin origin("our gear change");
    if (!item.mods.empty() && nativeEquipModded(a, item.form, item.mods)) return true;
    // A plain one: whatever build of it the actor has is replaced by the record's own.
    if (hasItem(a, item.form)) intro_skip::runConsole(std::format("\"{:08X}\".removeitem {:08X} 99", a->GetFormID(), item.form));
    return nativeEquip(a, item.form, true, true);
}

// ... and this item is taken off and out of its inventory.
bool takeOffItem(RE::Actor* a, std::uint32_t formId) {
    if (!a) return false;
    anim_spy::Origin origin("our gear change");
    nativeEquip(a, formId, false);
    if (hasItem(a, formId)) intro_skip::runConsole(std::format("\"{:08X}\".removeitem {:08X} 99", a->GetFormID(), formId));
    return true;
}


bool carriesItem(RE::Actor* a, std::uint32_t formId) { return hasItem(a, formId); }

bool wearCarried(RE::Actor* a, std::uint32_t formId, bool on) {
    if (!a || !hasItem(a, formId)) return false;
    anim_spy::Origin origin("our gear change");
    return nativeEquip(a, formId, on, false);
}

// Queues the calls that turn what the stand-in wears into what its player wears.
void Puppets::applyGear(Puppet& p, RE::Actor* actor, const Equipment& sent) {
    // Power armor pieces come with the suit: a stand-in wears them by getting into its own
    // copy of its player's frame (furniture.h). Put on by hand they were loose T-45 parts
    // on an unarmored body (Dec 21), and taken off by hand they would strip the suit.
    static const auto* paPiece = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ArmorTypePower");
    Equipment gear = sent;
    if (paPiece) {
        const auto before = gear.items.size();
        std::erase_if(gear.items, [](const EquippedItem& it) {
            auto* form = RE::TESForm::GetFormByID(it.form);
            auto* armor = form ? form->As<RE::TESObjectARMO>() : nullptr;
            return armor && static_cast<RE::BGSKeywordForm*>(armor)->HasKeyword(paPiece);
        });
        if (gear.items.size() != before)
            LOG_D(Gear, "{} power armor pieces left to the suit (not put on by hand)", before - gear.items.size());
    }
    auto has = [](const std::vector<EquippedItem>& list, const EquippedItem& it) {
        return std::find(list.begin(), list.end(), it) != list.end();
    };
    int removed = 0, added = 0;
    std::vector<EquippedItem> checked;  // what this change puts on, for the check at the end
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
        checked.push_back(item);
        if (!armor) p.redrawWeapon = true;  // done after the gear calls, if it is out then
        const auto form = item.form;
        const bool withMods = syncMods_ && !armor && !item.mods.empty();
        // A weapon's mods (receiver, barrel ...) are attached by script, one call each,
        // to the item the stand-in already carries.
        auto queueMods = [&] {
            for (const auto modId : item.mods) {
                p.jobs.push_back({std::format("AttachModToInventoryItem {:08X} {:08X}", form, modId),
                                  [form, modId](RE::Actor* a, CallbackPtr cb) {
                                      auto* modForm = RE::TESForm::GetFormByID(modId);
                                      auto* mod = modForm ? modForm->As<RE::BGSMod::Attachment::Mod>() : nullptr;
                                      if (!mod) return false;
                                      return callWithItem(a, "AttachModToInventoryItem", cb, form, mod);
                                  }});
            }
        };
        if (nativeGear_) {
            // Everything goes on the engine's way, weapons too: that is how the stand-in
            // held and fired its gun in retest 11. Retest 12 gave a modded weapon by
            // script instead (AddItem, the mods, EquipItem): every call came back done,
            // but the gun never reached its hand, and a shot played as a punch. Mods,
            // when asked for, are attached after the weapon is on; the gear check at
            // the end puts the weapon back should that take it off.
            if (withMods && modsKnown()) {
                // The weapon with its player's parts, built before it goes into the hand.
                p.jobs.push_back({std::format("native equip {:08X} with {} parts", form, item.mods.size()),
                                  [form, mods = item.mods](RE::Actor* a, CallbackPtr cb) {
                                      bool built = false;
                                      {
                                          anim_spy::Origin origin("our gear change");
                                          built = nativeEquipModded(a, form, mods);
                                      }
                                      if (!built) return runNative(a, cb, form, true);
                                      ++diag::counters().gearApplied;
                                      if (cb) (*cb)(RE::BSScript::Variable{});
                                      return true;
                                  }});
                continue;
            }
            p.jobs.push_back({std::format("native equip {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
                return runNative(a, cb, form, true);
            }});
            continue;
        }
        // The script route (gear_method = papyrus). EquipItem gives the item to the actor
        // first if it doesn't have one, so a separate AddItem is only needed when mods
        // must be attached to the item before it goes on.
        if (withMods) {
            p.jobs.push_back({std::format("AddItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
                return callWithItem(a, "AddItem", cb, form, 1, true);  // (Form, aiCount, abSilent)
            }});
            queueMods();
        }
        p.jobs.push_back({std::format("EquipItem {:08X}", form), [form](RE::Actor* a, CallbackPtr cb) {
            return callWithItem(a, "EquipItem", cb, form, true, true);  // (Form, abPreventRemoval, abSilent)
        }});
    }
    p.wornItems = gear.items;
    // Not hidden while in a suit: disabling an actor in power armor may drop it out of the suit.
    if (gearHidden_ && p.suitStage == 0 && p.jobs.size() > firstJob) {
        // Hidden while it changes: the game builds the body once, with everything on.
        p.jobs.insert(p.jobs.begin() + static_cast<std::ptrdiff_t>(firstJob),
                      Job{"Disable (gear change)", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Disable", cb, false); }});
        p.jobs.push_back({"Enable (gear change)", [](RE::Actor* a, CallbackPtr cb) { return callOn(a, "Enable", cb, false); }});
    }
    if (!checked.empty())
        p.jobs.push_back({"gear check", [checked = std::move(checked)](RE::Actor* a, CallbackPtr cb) {
            checkGear(a, checked);
            if (cb) (*cb)(RE::BSScript::Variable{});
            return true;
        }});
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

// A stand-in never fights on its own: whatever its player does arrives as that player's
// actions. Its AI still can pick a fight (third Steam test: the host punched his friend's
// stand-in, it turned on him and beat him down, and the friend saw none of it). The
// animation guard refuses the AI's own attack starts (anim_drive); here the fight itself
// is called off, when the game announces one and for as long as it counts us as an enemy.
void Puppets::keepPeace(RE::Actor* actor, Puppet& p, NetId id) {
    bool stop = anim_drive::takeCombat(actor);
    const char* why = "its AI started a fight";
    if (!stop && ++p.hostileTicks >= kTickRate / 2) {
        p.hostileTicks = 0;
        static const bool known = [] {
            const auto idh = RE::ID::Actor::GetHostileToActor;
            return crash_log::knowsId(idh.id()) && rtti::inGameImage(idh.address());
        }();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (known && player && actor->GetHostileToActor(player)) {
            stop = true;
            why = "it counts our character as an enemy";
        }
    }
    if (!stop) return;
    ++p.combatStops;
    const bool sent = fire(actor, "StopCombat");
    fire(actor, "StopCombatAlarm");
    if (p.combatStops <= 20)
        LOG_I(Spawn, "stand-in {:08X} of avatar {}: {}; called off ({}, time {})", actor->GetFormID(), id, why,
              sent ? "call sent" : "call REFUSED", p.combatStops);
}

void Puppets::remove(Puppet& p) {
    ++p.generation;  // ignore callbacks for the old one
    if (auto ref = p.handle.get()) {
        ++diag::counters().despawns;
        LOG_I(Spawn, "removing stand-in {:08X} ('{}')", ref->GetFormID(), p.name);

        p.following = false;
        // A stand-in in power armor gets out first, so our copy of the frame stays in the world.
        if (auto* a = ref->As<RE::Actor>(); a && p.suitRef && furniture::inPowerArmor(a)) {
            const bool sent = scriptSwitchToPowerArmor(a, nullptr);
            LOG_I(Sync, "power armor: stand-in {:08X} is taken away; out of {:08X} first ({})", a->GetFormID(), p.suitRef,
                  sent ? "call sent" : "call NOT sent");
        }
        anim_drive::release(ref->As<RE::Actor>());
        // Disable(bool abFadeOut): every argument must be given, or Papyrus logs
        // "Incorrect number of arguments passed. Expected 1, got 0" (retests 3-5).
        fire(ref.get(), "Disable", false);
        fire(ref.get(), "Delete");
    }
    if (auto marker = p.marker.get()) fire(marker.get(), "Delete");
    p.marker = {};
    p.haveFrameTarget = false;
    if (p.driven) anim_drive::release(p.driven);
    p.driven = nullptr;
    p.jobs.clear();
    p.jobRunning = false;
    p.pathRunning = false;
    p.seatRef = 0;
    p.seatGaveUp = 0;
    p.seatWait = 0;
    p.seatTries = 0;
    p.seatCheck = false;
    if (p.suitHidden) furniture::hideSuit(p.suitHidden, false);
    p.suitHidden = 0;
    p.suitRef = 0;
    p.suitStage = 0;
    p.suitWait = 0;
    p.suitTries = 0;
    p.suitLook = 0;
    p.suitClimb = 0;
    p.suitRefits = 0;
    p.suitGaveUp = 0;
}

// Power armor (furniture.h). True while the stand-in climbs into or out of a suit: then
// the game moves and animates it, and nothing of ours may. While it wears the suit its
// movement is copied as always (false).
bool Puppets::suit(RE::Actor* actor, Puppet& p, const ActorState& s) {
    const std::uint32_t want = p.suitGaveUp != p.suitUse ? p.suitUse : 0;
    if (!p.suitUse) p.suitGaveUp = 0;
    // A frame switched off because the stand-in would not get in: back when its player is
    // out of the suit (or in another one), where the stand-in stands, as its player's is.
    if (p.suitHidden && !furniture::suitHidden(p.suitHidden)) {
        p.suitHidden = 0;  // a loaded save has its own word on the frame: from the start again
        p.suitGaveUp = 0;
    }
    if (p.suitHidden && p.suitHidden != p.suitUse) {
        if (auto* form = RE::TESForm::GetFormByID(p.suitHidden); form && form->As<RE::TESObjectREFR>())
            intro_skip::runConsole(std::format("\"{:08X}\".moveto \"{:08X}\"", p.suitHidden, actor->GetFormID()));
        furniture::hideSuit(p.suitHidden, false);
        p.suitHidden = 0;
    }
    // No empty suit stands where its player walks around in it: the frame is switched off.
    auto giveUp = [&](std::uint32_t frame) {
        p.suitGaveUp = frame;
        p.suitRef = 0;
        p.suitStage = 0;
        p.suitHidden = frame;
        furniture::hideSuit(frame, true);
    };
    // A climb that is given up: the stand-in is taken out of whatever hold the frame has
    // on it (moved onto itself, the way out of furniture that works), and put in at once
    // a second later. Dec 22 test: asked while it stood stuck in its climb, the game did
    // not put it into the suit.
    auto dropClimb = [&] {
        intro_skip::runConsole(std::format("\"{0:08X}\".moveto \"{0:08X}\"", actor->GetFormID()));
        p.suitRef = 0;  // the update after the wait puts it in at once
        p.suitStage = 0;
        p.suitWait = kTickRate;
    };
    const bool busy = p.suitStage == 1 || p.suitStage == 2 || p.suitStage == 4;
    if (p.suitWait > 0) {
        --p.suitWait;
        return busy;
    }
    // Movement and animation start again from nothing: the suit has its own body and graph.
    auto fresh = [&] {
        if (p.driven) anim_drive::release(p.driven);
        p.driven = nullptr;
        p.haveFrameTarget = false;
        p.animMoving = -1;
        p.gait = -1;
        p.sprintOn = -1;
        p.weaponWant = -1;
        p.sneakWant = -1;
    };
    const bool in = furniture::inPowerArmor(actor);
    if (p.suitStage == 4) {  // getting out: done?
        if (in && p.suitTries < 3) {
            ++p.suitTries;
            const bool sent = scriptSwitchToPowerArmor(actor, nullptr);
            LOG_W(Sync, "power armor: avatar {}'s stand-in is still in its suit; out again, try {} ({})", s.id,
                  p.suitTries, sent ? "call sent" : "call NOT sent");
            p.suitWait = 3 * kTickRate;
            return true;
        }
        LOG_I(Sync, "power armor: avatar {}'s stand-in is {} of its suit", s.id, in ? "STILL NOT out" : "out");
        p.suitStage = 0;
        p.suitTries = 0;
        fresh();
        return false;
    }
    if ((!want || want != p.suitRef) && p.suitRef) {
        // Its player got out (or into another frame): the stand-in gets out where it stands,
        // and our frame is left there, as its player's is.
        const bool wasIn = p.suitStage == 3 || in;
        p.suitRef = 0;
        p.suitTries = 0;
        p.suitRefits = 0;
        if (!wasIn) {
            p.suitStage = 0;
            fresh();
            return false;
        }
        fresh();
        const bool sent = scriptSwitchToPowerArmor(actor, nullptr);
        LOG_I(Sync, "power armor: avatar {} ('{}') got out of its suit; its stand-in gets out ({})", s.id, p.name,
              sent ? "call sent" : "call NOT sent");
        p.suitStage = 4;
        p.suitWait = 3 * kTickRate;
        return true;
    }
    if (!want) {
        p.suitTries = 0;
        p.suitRefits = 0;
        // In a suit nobody asked for: a climb that went on after its player turned out not
        // to be getting in. Out again.
        if (!p.suitUse && in && p.suitStage == 0) {
            fresh();
            scriptSwitchToPowerArmor(actor, nullptr);
            LOG_I(Sync, "power armor: avatar {}'s stand-in is in a suit its player is not in; it gets out", s.id);
            p.suitStage = 4;
            p.suitWait = 3 * kTickRate;
            return true;
        }
        return false;
    }
    auto* form = RE::TESForm::GetFormByID(want);
    auto* frame = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (want != p.suitRef) {
        if (!actor->Get3D() || !frame) return false;
        fresh();
        const auto at = actor->GetPosition();
        const auto fp = frame->GetPosition();
        const float meters = std::hypot(at.x - fp.x, at.y - fp.y) / 70.f;
        // The game's own way first (its enter animation, as on its player's PC); the frame
        // has to be right there for that. Otherwise, and on any later try, at once.
        const bool animated = furniture::powerArmorAnimated() && p.suitTries == 0 && meters < 3.f && frame->Get3D() &&
                              !frame->IsDisabled();
        const bool sent = animated ? scriptActivateBy(frame, actor) : scriptSwitchToPowerArmor(actor, frame);
        ++p.suitTries;
        LOG_I(Sync, "power armor: avatar {} ('{}') is in {:08X} (ours {:08X}, {:.1f} m from its stand-in); {}, try {} ({})",
              s.id, p.name, s.furniture, want, meters,
              animated ? "its stand-in climbs in (the frame's own activation)" : "its stand-in is put in at once (SwitchToPowerArmor)",
              p.suitTries, sent ? "call sent" : "call NOT sent");
        p.suitRef = want;
        p.suitStage = animated ? 1 : 2;
        p.suitClimb = 0;
        // Climbing in takes the game about ten seconds (12 s from the key to "in" on its
        // player's PC, Dec 22): looked at every second, not once after four.
        p.suitWait = (animated ? 1 : 3) * kTickRate;
        return true;
    }
    if (p.suitStage == 1 || p.suitStage == 2) {
        if (in) {
            LOG_I(Sync, "power armor: avatar {}'s stand-in is in {:08X} ({}, try {})", s.id, want,
                  p.suitStage == 1 ? "climbed in" : "put in at once", p.suitTries);
            p.suitStage = 3;
            p.suitLook = 0;
            fresh();
            return false;
        }
        if (p.suitStage == 1) {
            // Still climbing? Its player walking away from where the frame stands is in the
            // suit already (we may have heard of it only then): no more waiting.
            ++p.suitClimb;
            const float away = frame ? dist2d(frame->GetPosition(), s.pos) / 70.f : 0.f;
            if (away > kSuitWalkedMeters && p.suitClimb >= 2) {
                LOG_I(Sync, "power armor: avatar {}'s player is {:.1f} m from {:08X}, so in the suit and walking, {} s into "
                            "its stand-in's climb; put in at once instead",
                      s.id, away, want, p.suitClimb);
                dropClimb();
                return true;
            }
            if (p.suitClimb < kSuitClimbSeconds) {
                p.suitWait = kTickRate;
                return true;
            }
        }
        if (p.suitTries < 3) {
            LOG_W(Sync, "power armor: avatar {}'s stand-in did NOT get into {:08X} ({}); trying again at once", s.id, want,
                  p.suitStage == 1 ? std::format("climbing in, {} s", p.suitClimb) : std::string("put in at once"));
            if (p.suitStage == 1) {
                dropClimb();
            } else {
                p.suitRef = 0;  // the next update puts it in again
                p.suitStage = 0;
            }
            return true;
        }
        LOG_W(Sync, "power armor: avatar {}'s stand-in did NOT get into {:08X} after {} tries; it stays out, and our "
                    "frame is switched off and blocked here while its player wears the suit",
              s.id, want, p.suitTries);
        giveUp(want);
        return false;
    }
    if (p.suitStage == 3 && ++p.suitLook >= kTickRate) {
        p.suitLook = 0;
        if (!in) {
            // Its own AI may take an NPC out of power armor when there is no fight.
            if (p.suitRefits < 5 && frame) {
                ++p.suitRefits;
                fresh();
                const bool sent = scriptSwitchToPowerArmor(actor, frame);
                LOG_W(Sync, "power armor: avatar {}'s stand-in left {:08X} by itself while its player is still in; put "
                            "back at once ({} of 5) ({})",
                      s.id, want, p.suitRefits, sent ? "call sent" : "call NOT sent");
                p.suitStage = 2;
                p.suitWait = 2 * kTickRate;
                return true;
            }
            LOG_W(Sync, "power armor: avatar {}'s stand-in keeps leaving {:08X}; it stays out, our frame is switched off "
                        "and blocked here while its player wears the suit",
                  s.id, want);
            giveUp(want);
        }
    }
    return false;
}

// Furniture (furniture.h). True while the stand-in is in furniture (or being put in):
// then the game places and animates it, and nothing of ours may move it.
bool Puppets::seat(RE::Actor* actor, Puppet& p, const ActorState& s) {
    const std::uint32_t want = furniture::syncOn() && p.seatGaveUp != p.seatUse ? p.seatUse : 0;
    if (!p.seatUse) p.seatGaveUp = 0;
    if (p.seatWait > 0) {
        --p.seatWait;
        return p.seatRef != 0;
    }
    if (want != p.seatRef && p.seatRef) {
        // Its player got up (or moved to another piece): moving an NPC onto itself is the
        // one call known to get it out of furniture. Then its movement is copied again.
        const bool sent = scriptMoveTo(actor, actor);
        LOG_I(Sync, "furniture: avatar {} ('{}') got up from {:08X}; its stand-in is taken out ({})", s.id, p.name,
              p.seatRef, sent ? "call sent" : "call NOT sent");
        p.seatRef = 0;
        p.seatCheck = false;
        p.seatWait = kTickRate / 4;
        // Movement and animation start again from nothing.
        p.animMoving = -1;
        p.gait = -1;
        p.sprintOn = -1;
        p.weaponWant = -1;
        p.sneakWant = -1;
        return false;
    }
    if (!want) {
        p.seatTries = 0;
        return false;
    }
    if (want != p.seatRef) {
        auto* form = RE::TESForm::GetFormByID(want);
        auto* target = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (!actor->Get3D() || !target) return false;
        // Nothing of ours drives it while it is in.
        if (p.driven) anim_drive::release(p.driven);
        p.driven = nullptr;
        p.haveFrameTarget = false;
        const bool sent = scriptSnapInto(actor, target);
        ++p.seatTries;
        LOG_I(Sync, "furniture: avatar {} ('{}') uses {:08X} (theirs {:08X}); putting its stand-in into it, try {} ({})",
              s.id, p.name, want, s.furniture, p.seatTries, sent ? "call sent" : "call NOT sent");
        p.seatRef = want;
        p.seatWait = 2 * kTickRate;
        p.seatCheck = true;
        return true;
    }
    if (p.seatCheck) {
        p.seatCheck = false;
        const auto state = static_cast<int>(actor->DoGetSitSleepState());
        auto* form = RE::TESForm::GetFormByID(want);
        auto* target = form ? form->As<RE::TESObjectREFR>() : nullptr;
        const auto at = actor->GetPosition();
        const auto fp = target ? target->GetPosition() : at;
        const float meters = std::hypot(at.x - fp.x, at.y - fp.y) / 70.f;
        if (state != 0) {
            LOG_I(Sync, "furniture: avatar {}'s stand-in is in {:08X} (sit state {}, {:.1f} m from its centre)", s.id, want,
                  state, meters);
        } else if (p.seatTries < 3) {
            LOG_W(Sync, "furniture: avatar {}'s stand-in did NOT go into {:08X} (sit state 0, {:.1f} m from it); trying again",
                  s.id, want, meters);
            p.seatRef = 0;  // the next update puts it in again
            return true;
        } else {
            LOG_W(Sync, "furniture: avatar {}'s stand-in did NOT go into {:08X} after {} tries (is someone else on it "
                        "here?); it stays standing where its player is",
                  s.id, want, p.seatTries);
            p.seatGaveUp = want;
            p.seatRef = 0;
            return false;
        }
    }
    return true;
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
    furniture::clear();
    for (auto& [id, p] : puppets_) remove(p);
    puppets_.clear();
    anim_drive::releaseAll();
    std::scoped_lock lock(debugMtx_);
    debugLines_.clear();
}

}  // namespace wp::plugin

namespace wp::plugin {

std::vector<std::string> Puppets::debugLines() const {
    std::vector<std::string> lines;
    {
        std::scoped_lock lock(debugMtx_);
        lines = debugLines_;
    }
    for (auto& line : furniture::debugLines()) lines.push_back(std::move(line));
    return lines;
}

bool resetAnimArchetype(RE::Actor* actor) {
    if (!actor) return false;
    return fire(actor, "ChangeAnimArchetype", static_cast<RE::BGSKeyword*>(nullptr));
}

// The host's world can hurt another player only through that player's stand-in here.
// The stand-in takes the hit with the gear its player wears; what it lost is the damage,
// sent to its player's own game, and the stand-in is topped up again.
void Puppets::trackDamage(RE::Actor* actor, Puppet& p, NetId id) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    if (!p.vulnerableSet) {
        if (p.readyTicks < kTickRate) return;  // a second after its body loaded
        p.vulnerableSet = true;
        const float before = actor->GetPermanentActorValue(*avs->health);
        actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kPermanent, *avs->health, 100000.f);
        const float full = actor->GetPermanentActorValue(*avs->health);
        actor->RestoreActorValue(*avs->health, 200000.f);
        const bool sent = fire(actor, "SetGhost", false);
        LOG_I(Sync, "damage: avatar {}'s stand-in can be hit now (ghost off: {}); health pool {:.0f} -> {:.0f}, at {:.0f}",
              id, sent ? "call sent" : "call REFUSED", before, full, actor->GetActorValue(*avs->health));
        return;
    }
    // Our own character attacking (for friendly fire): looked at every tick, a punch is short.
    const auto now = std::chrono::steady_clock::now();
    if (auto* player = RE::PlayerCharacter::GetSingleton();
        player && (static_cast<unsigned>(player->gunState) == 8u || static_cast<unsigned>(player->meleeAttackState) != 0u))
        ownAttackAt_ = now;
    const float full = actor->GetPermanentActorValue(*avs->health);
    const float drop = full - actor->GetActorValue(*avs->health);
    if (drop < 0.5f) return;
    actor->RestoreActorValue(*avs->health, drop);
    // Friendly fire off: what the stand-in lost while our own character was attacking and
    // no enemy was on it came from us, and is not passed on. (With an enemy on it too the
    // two can't be told apart, and it is passed on.)
    if (!friendlyFire_ && ownAttackAt_ != std::chrono::steady_clock::time_point{} &&
        now - ownAttackAt_ < std::chrono::milliseconds(1500) && aggro::enemiesOn(id) == 0) {
        if (p.hitLogs++ < 40)
            LOG_I(Sync, "damage: avatar {}'s stand-in lost {:.0f} health to our own character's attack; not passed on "
                        "(friendly_fire = 0)",
                  id, drop);
        return;
    }
    p.damageTaken += drop;
    if (p.hitLogs++ < 40)
        LOG_D(Sync, "damage: avatar {}'s stand-in lost {:.0f} health in our game; sent to its player ({:.0f} so far)", id,
              drop, p.damageTaken);
    std::scoped_lock lock(hitMtx_);
    if (hits_.size() < 256) hits_.push_back({id, drop});
}

std::vector<Puppets::PlayerHit> Puppets::takeHits() {
    std::scoped_lock lock(hitMtx_);
    return std::exchange(hits_, {});
}

std::vector<Puppets::StandIn> Puppets::standIns() {
    std::vector<StandIn> out;
    for (auto& [id, p] : puppets_) {
        if (p.pending || !p.haveFrameTarget) continue;
        auto ref = p.handle.get();
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (actor && !actor->IsDisabled() && actor->Get3D()) out.push_back({id, actor, p.frameTarget, p.owner});
    }
    return out;
}

void Puppets::letFall(PlayerId owner, float seconds) {
    const auto until = seconds > 0.f ? std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(seconds * 1000.f))
                                     : std::chrono::steady_clock::time_point{};
    for (auto& [id, p] : puppets_)
        if (p.owner == owner) p.fallUntil = until;
}

std::vector<std::pair<PlayerId, RE::Actor*>> Puppets::bodies() {
    std::vector<std::pair<PlayerId, RE::Actor*>> out;
    for (auto& [id, p] : puppets_) {
        if (p.pending || p.away || p.far || p.owner == kNoPlayer) continue;
        auto ref = p.handle.get();
        auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
        if (actor && !actor->IsDisabled() && actor->Get3D()) out.emplace_back(p.owner, actor);
    }
    return out;
}

namespace {
// Hands the reference a script call returned (PlaceActorAtMe) to the game thread, by id.
class PlacedCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit PlacedCallback(std::function<void(std::uint32_t)> done) : done_(std::move(done)) {}

    void operator()(RE::BSScript::Variable result) override {
        std::uint32_t id = 0;
        auto v = vm();
        if (result.is<RE::BSScript::Object>() && v) {
            if (auto obj = RE::BSScript::get<RE::BSScript::Object>(result)) {
                const auto& handles = v->GetObjectHandlePolicy();
                const auto handle = obj->GetHandle();
                std::uint32_t type = 0;
                if (handles.GetHandleType(handle, type))
                    if (auto* ref = static_cast<RE::TESObjectREFR*>(handles.GetObjectForHandle(type, handle)))
                        id = ref->GetFormID();
            }
        }
        main_thread::post([done = done_, id] { done(id); });
    }
    void CallQueued() override {}
    void CallCanceled() override {
        main_thread::post([done = done_] { done(0); });
    }
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    std::function<void(std::uint32_t)> done_;
};
}  // namespace

bool placeActor(std::uint32_t baseForm, std::function<void(std::uint32_t)> done) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(baseForm);
    auto* base = form ? form->As<RE::TESNPC>() : nullptr;
    if (!player || !player->parentCell || !base) return false;
    CallbackPtr cb{new PlacedCallback(std::move(done))};
    // PlaceActorAtMe(ActorBase, int aiLevelMod, EncounterZone akZone); 4 = no level change.
    return callOn(player, "PlaceActorAtMe", cb, base, 4, static_cast<RE::BGSEncounterZone*>(nullptr));
}

namespace {
// Hands a script call's yes/no answer to the game thread.
class BoolCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit BoolCallback(std::function<void(bool answered, bool value)> done) : done_(std::move(done)) {}

    void operator()(RE::BSScript::Variable result) override {
        const bool answered = result.is<bool>();
        const bool value = answered && RE::BSScript::get<bool>(result);
        main_thread::post([done = done_, answered, value] { done(answered, value); });
    }
    void CallQueued() override {}
    void CallCanceled() override {
        main_thread::post([done = done_] { done(false, false); });
    }
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    std::function<void(bool, bool)> done_;
};

// An Int answer (GetCurrentDestructionStage), handed to `done` on the game thread.
class IntCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit IntCallback(std::function<void(bool answered, int value)> done) : done_(std::move(done)) {}

    void operator()(RE::BSScript::Variable result) override {
        const bool answered = result.is<std::int32_t>();
        const int value = answered ? static_cast<int>(RE::BSScript::get<std::int32_t>(result)) : 0;
        main_thread::post([done = done_, answered, value] { done(answered, value); });
    }
    void CallQueued() override {}
    void CallCanceled() override {
        main_thread::post([done = done_] { done(false, 0); });
    }
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    std::function<void(bool, int)> done_;
};
}  // namespace

bool scriptDestructionStage(RE::TESObjectREFR* ref, std::function<void(bool answered, int stage)> done) {
    if (!ref) return false;
    CallbackPtr cb{new IntCallback(std::move(done))};
    return callOn(ref, "GetCurrentDestructionStage", cb);
}
bool scriptDamageObject(RE::TESObjectREFR* ref, float damage) { return ref && fire(ref, "DamageObject", damage); }

bool scriptIsDismembered(RE::Actor* actor, const char* part, std::function<void(bool answered, bool off)> done) {
    if (!actor || !part) return false;
    CallbackPtr cb{new BoolCallback(std::move(done))};
    return callOn(actor, "IsDismembered", cb, RE::BSFixedString(part));
}
bool scriptDismember(RE::Actor* actor, const char* part, bool explode) {
    return actor && part && fire(actor, "Dismember", RE::BSFixedString(part), explode, true, false);
}

bool scriptPlayImpact(RE::Actor* from, RE::BGSImpactDataSet* set, const char* node, float dx, float dy, float dz, float length) {
    // ObjectReference.PlayImpactEffect(ImpactDataSet akImpactEffect, string asNodeName, float afPickDirX,
    // float afPickDirY, float afPickDirZ, float afPickLength, bool abApplyNodeRotation, bool abUseNodeLocalRotation).
    return from && set && node &&
           fire(from, "PlayImpactEffect", set, RE::BSFixedString(node), dx, dy, dz, length, false, false);
}

bool scriptBloodyMess(RE::Actor* actor, const char* part) {
    return actor && part && fire(actor, "Dismember", RE::BSFixedString(part), true, true, true);
}

bool scriptPushAway(RE::TESObjectREFR* from, RE::Actor* actor, float force) {
    return from && actor && fire(from, "PushActorAway", actor, force);
}

bool scriptUseItem(RE::Actor* actor, std::uint32_t alchForm) {
    auto* form = RE::TESForm::GetFormByID(alchForm);
    auto* item = form ? form->As<RE::AlchemyItem>() : nullptr;
    if (!actor || !item) return false;
    // EquipItem(Form akItem, ...): the parameter is a plain Form.
    return fire(actor, "EquipItem", static_cast<RE::TESForm*>(item), false, true);
}

bool scriptApplySpell(RE::Actor* caster, std::uint32_t spellForm, RE::TESObjectREFR* target) {
    auto* form = RE::TESForm::GetFormByID(spellForm);
    auto* spell = form ? form->As<RE::SpellItem>() : nullptr;
    if (!caster || !spell || !target) return false;
    return fire(caster, "DoCombatSpellApply", spell, target);
}

namespace {
RE::BSTSmartPointer<RE::BSScript::Object> effectObject(RE::ActiveEffect* effect, const char* className) {
    RE::BSTSmartPointer<RE::BSScript::Object> object;
    auto v = vm();
    if (!v || !effect) return object;
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(static_cast<std::uint32_t>(RE::ActiveEffect::TYPE_ID), effect);
    if (h == handles.EmptyHandle()) return object;
    v->FindBoundObject(h, className, false, object, false);
    return object;
}
}  // namespace

std::optional<bool> effectScriptBool(RE::ActiveEffect* effect, const char* className, const char* property) {
    const auto object = effectObject(effect, className);
    const auto* var = object ? object->GetProperty(RE::BSFixedString(property)) : nullptr;
    if (!var || !var->is<bool>()) return std::nullopt;
    return RE::BSScript::get<bool>(*var);
}

bool setEffectScriptBool(RE::ActiveEffect* effect, const char* className, const char* property, bool value) {
    const auto object = effectObject(effect, className);
    auto* var = object ? object->GetProperty(RE::BSFixedString(property)) : nullptr;
    if (!var || !var->is<bool>()) return false;
    *var = value;
    return true;
}

bool scriptHasSight(RE::Actor* viewer, RE::Actor* target, std::function<void(bool answered, bool sees)> done) {
    if (!viewer || !target) return false;
    CallbackPtr cb{new BoolCallback(std::move(done))};
    return callOn(viewer, "HasDetectionLOS", cb, static_cast<RE::TESObjectREFR*>(target));
}

// A loose object placed straight through the engine, where it should lie. The script call
// below can't do it: it is refused with "Type mismatch for argument 1" for every record
// that isn't an actor (91 times in the fifth Steam test's Papyrus log).
std::uint32_t placeObjectAt(std::uint32_t baseForm, const RE::NiPoint3& pos, const RE::NiPoint3& angle) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* dh = RE::TESDataHandler::GetSingleton();
    auto* cell = player ? player->parentCell : nullptr;
    auto* form = RE::TESForm::GetFormByID(baseForm);
    auto* object = form ? form->As<RE::TESBoundObject>() : nullptr;
    if (!object || !dh || !cell) return 0;
    RE::NEW_REFR_DATA data;
    data.location = pos;
    data.direction = angle;
    data.object = object;
    if (cell->IsInterior()) data.interior = cell;
    else data.world = cell->worldSpace;
    const auto handle = dh->CreateReferenceAtLocation(data);
    const auto ref = handle.get();
    return ref ? ref->GetFormID() : 0u;
}

bool placeObject(std::uint32_t baseForm, std::function<void(std::uint32_t)> done) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(baseForm);
    if (!player || !player->parentCell || !form) return false;
    CallbackPtr cb{new PlacedCallback(std::move(done))};
    // PlaceAtMe(Form akFormToPlace, int aiCount, bool abForcePersist, bool abInitiallyDisabled,
    // bool abDeleteWhenAble).
    return callOn(player, "PlaceAtMe", cb, form, 1, false, false, true);
}

bool scriptPlaceAtMe(RE::TESObjectREFR* at, std::uint32_t baseForm) {
    auto* form = RE::TESForm::GetFormByID(baseForm);
    if (!at || !form) return false;
    return fire(at, "PlaceAtMe", form, 1, false, false, true);
}

bool scriptTranslateTo(RE::TESObjectREFR* ref, float x, float y, float z, float ax, float ay, float az, float speed) {
    return ref && fire(ref, "TranslateTo", x, y, z, ax, ay, az, speed, 0.0f);
}
bool scriptStopTranslation(RE::TESObjectREFR* ref) { return ref && fire(ref, "StopTranslation"); }
bool scriptSetPosition(RE::TESObjectREFR* ref, float x, float y, float z) { return ref && fire(ref, "SetPosition", x, y, z); }
bool scriptSetAngle(RE::TESObjectREFR* ref, float ax, float ay, float az) { return ref && fire(ref, "SetAngle", ax, ay, az); }
// ObjectReference.SetMotionType(aeMotionType, abAllowActivate): 1 = dynamic (physics moves it), 2 = keyframed (only we do).
bool scriptSetMotionType(RE::TESObjectREFR* ref, int type) { return ref && fire(ref, "SetMotionType", type, true); }

bool hasScript(RE::TESObjectREFR* ref, const char* className) {
    return ref && className && *className && boundObject(ref, className) != nullptr;
}

bool scriptEnable(RE::TESObjectREFR* ref, bool on) { return ref && fire(ref, on ? "Enable" : "Disable", false); }
bool scriptDelete(RE::TESObjectREFR* ref) { return ref && fire(ref, "Delete"); }
bool scriptRestrain(RE::Actor* actor, bool on) { return actor && fire(actor, "SetRestrained", on); }
bool scriptStartCombat(RE::Actor* enemy, RE::Actor* target) {
    return enemy && target && fire(enemy, "StartCombat", target, true);
}

bool scriptNoBleedoutRecovery(RE::Actor* actor, bool on) { return actor && fire(actor, "SetNoBleedoutRecovery", on); }
bool scriptResetHealthAndLimbs(RE::Actor* actor) { return actor && fire(actor, "ResetHealthAndLimbs"); }
bool scriptMoveTo(RE::TESObjectREFR* ref, RE::TESObjectREFR* target) {
    // ObjectReference.MoveTo(akTarget, afXOffset, afYOffset, afZOffset, abMatchRotation); every argument given.
    return ref && target && fire(ref, "MoveTo", target, 0.f, 0.f, 0.f, true);
}
bool scriptMoveNear(RE::TESObjectREFR* ref, RE::TESObjectREFR* target, float dx, float dy, float dz) {
    return ref && target && fire(ref, "MoveTo", target, dx, dy, dz, false);
}

bool scriptKill(RE::Actor* actor, RE::Actor* killer) {
    if (!actor) return false;
    return fire(actor, "Kill", killer);
}
bool scriptResurrect(RE::Actor* actor) { return actor && fire(actor, "Resurrect"); }
bool scriptBlockActivation(RE::TESObjectREFR* ref, bool blocked, bool hideText) {
    return ref && fire(ref, "BlockActivation", blocked, hideText);
}
bool scriptSnapInto(RE::Actor* actor, RE::TESObjectREFR* furniture) {
    return actor && furniture && fire(actor, "SnapIntoInteraction", furniture);
}
// Actor.SwitchToPowerArmor(frame): the actor is in that suit at once (the frame comes to
// it); no frame = out of its suit. Through the console's CallFunction: our own script call
// with the frame as its argument was thrown out by the game on both PCs in the Dec 22 test
// ("Type mismatch for argument 1" in the Papyrus log, at the second of every try), so no
// stand-in ever got in and the empty frame stayed where it stood. The console finds the
// frame by its id itself.
bool scriptSwitchToPowerArmor(RE::Actor* actor, RE::TESObjectREFR* frame) {
    if (!actor) return false;
    if (frame) {
        intro_skip::runConsole(std::format("\"{:08X}\".cf \"Actor.SwitchToPowerArmor\" {:08X}", actor->GetFormID(),
                                           frame->GetFormID()));
        return true;
    }
    // Out: the console call without a frame, and our own call with None (no object to
    // mistype). Either one is enough, and a second "get out" does nothing.
    intro_skip::runConsole(std::format("\"{:08X}\".cf \"Actor.SwitchToPowerArmor\"", actor->GetFormID()));
    fire(actor, "SwitchToPowerArmor", static_cast<RE::TESObjectREFR*>(nullptr));
    return true;
}
bool scriptActivateBy(RE::TESObjectREFR* ref, RE::TESObjectREFR* by) {
    return ref && by && fire(ref, "Activate", by, true);
}
bool scriptUseBy(RE::TESObjectREFR* ref, RE::TESObjectREFR* by) {
    return ref && by && fire(ref, "Activate", by, false);
}
bool scriptSetUnconscious(RE::Actor* actor, bool on) { return actor && fire(actor, "SetUnconscious", on); }
bool scriptOpenInventory(RE::Actor* actor) { return actor && fire(actor, "OpenInventory", true); }

}  // namespace wp::plugin
