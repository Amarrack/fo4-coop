#pragma once
// How a player's own character is, on every PC (the wire message is PlayerStatus).
//
// Our own character is read twice a second and the others are told whenever something
// changed:
//  - Crippled limbs (head, torso, both arms, both legs: the game's own limb conditions).
//  - Radiation, in points out of 1000.
//  - Addictions (the game's addiction spells at work in the character) and survival
//    illnesses (the records Survival difficulty hands out: infection, fatigue ...).
//  - Perks, out of a short list that matters to other games: taking less damage
//    (Toughness, Refractor, Rad Resistant, Adamantium Skeleton, Moving Target, Rooted),
//    Ricochet, and Sneak.
//
// What the others do with it:
//  - Nameplate (INI status_plate): the far end of the health bar turns dark red for the
//    radiation, and a line under the bar names crippled limbs, radiation, addictions and
//    illnesses.
//  - Stand-in limbs (INI status_limbs): the stand-in gets the same limbs crippled through the
//    game's own limb conditions, so it limps as its player does, and gets them back when
//    its player is healed.
//  - Stand-in perks (INI status_perks), on the host only: the host's game works out what
//    its enemies do to a guest (they hit the guest's stand-in there, see Puppets::
//    measureDamage), so that stand-in holds the guest's perks from the list: damage is taken
//    off as the guest's own game would take it off, an enemy's shot can ricochet off it, and
//    enemies notice it as late as they would notice the guest. What a player's own attacks
//    do is worked out in its own game with its own perks already.
//
// INI sync_status switches all of it. Log lines start "status:".
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::status {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session
// Session thread, every tick of a session: our own character's status when it changed
// since the last call (and once at the start).
std::optional<PlayerStatus> take();
// Game thread: another player's status (or how it stood before we joined).
void apply(const PlayerStatus& s);
// Game thread: that player left.
void playerLeft(PlayerId id);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

// What a nameplate shows of a player's status. Any thread.
struct Plate {
    float       rads = 0.f;   // 0 to 1: the part of the health bar radiation has taken
    std::string line;         // "RADS 250  L.LEG  Jet Addiction", empty = nothing to say
};
Plate plateOf(PlayerId id);

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::status
