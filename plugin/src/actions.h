#pragma once
// Game actions on stand-ins. When a player presses a key, the game turns it into an
// "action" (start sprinting, draw, attack ...) and then chooses the animation that fits
// the character's current state. We do the same for a stand-in: ask the game to perform
// the action on it and let the game choose, instead of pushing animation names or
// values that only fit the player's own animation graph.
#include <optional>
#include <string_view>

namespace wp::plugin::actions {

enum class Id {
    SprintStart, SprintStop, Draw, Sheath, RightAttack, RightRelease, RightPowerAttack, Melee, LeftAttack,
    LeftRelease, Reload, MoveStart, MoveStop, Sighted, SightedRelease, Count
};

const char* name(Id id);
// Game thread. True when the game accepted the action for this actor.
bool perform(RE::Actor* actor, Id id);
// The action behind one of the player's own animation events, when there is one
// ("SprintStart", "WeapEquip", "meleeattackStart" ...).
std::optional<Id> forEvent(std::string_view event);

}  // namespace wp::plugin::actions
