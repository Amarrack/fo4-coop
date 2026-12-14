#include "actions.h"

#include <array>
#include <cctype>
#include <string>
#include <unordered_set>

#include "anim_spy.h"
#include "diag.h"

namespace wp::plugin::actions {
namespace {

struct Entry {
    const char*        editorId;
    RE::DEFAULT_OBJECT slot;  // the game's built-in slot for the same action, as a second way to find it
};
constexpr std::array<Entry, static_cast<std::size_t>(Id::Count)> kEntries{{
    {"ActionSprintStart", RE::DEFAULT_OBJECT::kActionSprintStart},
    {"ActionSprintStop", RE::DEFAULT_OBJECT::kActionSprintStop},
    {"ActionDraw", RE::DEFAULT_OBJECT::kActionDraw},
    {"ActionSheath", RE::DEFAULT_OBJECT::kActionSheath},
    {"ActionRightAttack", RE::DEFAULT_OBJECT::kActionRightAttack},
    {"ActionRightRelease", RE::DEFAULT_OBJECT::kActionRightRelease},
    {"ActionRightPowerAttack", RE::DEFAULT_OBJECT::kActionRightPowerAttack},
    {"ActionMelee", RE::DEFAULT_OBJECT::kActionMelee},
    {"ActionLeftAttack", RE::DEFAULT_OBJECT::kActionLeftAttack},
    {"ActionLeftRelease", RE::DEFAULT_OBJECT::kActionLeftRelease},
    {"ActionReload", RE::DEFAULT_OBJECT::kActionReload},
    {"ActionMoveStart", RE::DEFAULT_OBJECT::kActionMoveStart},
    {"ActionMoveStop", RE::DEFAULT_OBJECT::kActionMoveStop},
    {"ActionSighted", RE::DEFAULT_OBJECT::kActionSighted},
    {"ActionSightedRelease", RE::DEFAULT_OBJECT::kActionSightedRelease},
}};

std::array<RE::BGSAction*, static_cast<std::size_t>(Id::Count)> g_forms{};  // game thread
bool                                                            g_resolved = false;

// Finds each action form once: by its editor name, else through the game's built-in
// slot (only when what sits there really is an action with that name or no name).
void resolve() {
    if (g_resolved) return;
    g_resolved = true;
    const auto* defaults = RE::BGSDefaultObjectManager::GetSingleton();
    for (std::size_t i = 0; i < kEntries.size(); ++i) {
        const auto& e = kEntries[i];
        auto* action = RE::TESForm::GetFormByEditorID<RE::BGSAction>(e.editorId);
        const char* how = "by name";
        if (!action && defaults) {
            if (auto* form = defaults->GetDefaultObject(e.slot); form && form->Is(RE::ENUM_FORM_ID::kAACT)) {
                const char* id = form->GetFormEditorID();
                if (!id || !*id || _stricmp(id, e.editorId) == 0) {
                    action = static_cast<RE::BGSAction*>(form);
                    how = "from the game's built-in slot";
                }
            }
        }
        g_forms[i] = action;
        if (action) LOG_I(Anim, "game action {}: form {:08X}, found {}", e.editorId, action->GetFormID(), how);
        else LOG_W(Anim, "game action {}: MISSING; stand-ins fall back to plain animation events for it", e.editorId);
    }
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

}  // namespace

const char* name(Id id) { return kEntries[static_cast<std::size_t>(id)].editorId; }

bool perform(RE::Actor* actor, Id id) {
    if (!actor) return false;
    resolve();
    auto* action = g_forms[static_cast<std::size_t>(id)];
    if (!action) return false;
    bool ok = false;
    {
        anim_spy::Origin origin(name(id));  // events that follow are the game's answer to this action
        ok = actor->PerformAction(action, nullptr);
    }
    // Each action and answer once, with the stand-in's state at that moment.
    static std::unordered_set<std::string> logged;
    if (logged.size() < 200 && logged.insert(std::string(name(id)) + (ok ? "+" : "-")).second)
        LOG_I(Anim, "game action {} on stand-in {:08X}: {}; {}", name(id), actor->GetFormID(),
              ok ? "accepted" : "REFUSED", anim_spy::actorState(actor));
    return ok;
}

std::optional<Id> forEvent(std::string_view event) {
    const auto e = lower(event);
    if (e == "sprintstart") return Id::SprintStart;
    if (e == "sprintstop") return Id::SprintStop;
    if (e == "weapequip" || e == "weapondraw") return Id::Draw;
    if (e == "unequip" || e == "weapunequip" || e == "weaponsheathe") return Id::Sheath;
    if (e.find("attackpower") != std::string::npos && e.ends_with("start")) return Id::RightPowerAttack;
    if (e.starts_with("meleeattack") && e.ends_with("start")) return Id::RightAttack;
    if (e == "attackstart" || e == "weaponfire") return Id::RightAttack;
    if (e == "attackrelease") return Id::RightRelease;
    if (e == "blockstart") return Id::LeftAttack;
    if (e == "blockstop") return Id::LeftRelease;
    if (e == "reloadstart") return Id::Reload;
    if (e.ends_with("sightedstart")) return Id::Sighted;
    if (e.ends_with("sightedend")) return Id::SightedRelease;
    return std::nullopt;
}

}  // namespace wp::plugin::actions
