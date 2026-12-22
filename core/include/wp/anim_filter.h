#pragma once
// Animation events that must not be replayed on another machine as a bare event name.
//
// Most events ("MoveStart", "attackStart", "reloadStart" ...) only move an actor's
// animation from one state to another, and play the same wherever they are sent. A few
// only work after the game has prepared the actor for them:
//
//  - Sitting down, lying down and getting up again ("sitStartFromStand",
//    "g_idleSitInstant", "sleepStart..." ...). The game first puts the actor into the
//    piece of furniture and loads that furniture's animations into the actor's graph.
//    Sent to an actor that is not in the furniture, or is only just going into it, the
//    graph is asked for animations it does not hold. Dec 21 test: the host's
//    "sitStartFromStand" replayed on a raider crashed the guest's game inside the
//    animation system.
//  - Paired animations ("pa_..."): two actors play one animation together, set up by
//    the game for both. One half alone has no partner.
//
// Game-agnostic: only the name is looked at.
#include <string_view>

namespace wp {

// True when `event` needs the game to have prepared the actor first (see above).
// Any case: the game's own names are not consistent ("sitStart", "SitStop").
bool animEventNeedsGameSetup(std::string_view event);

}  // namespace wp
