#pragma once
// Who enemies attack: the host's game side of the threat rules (wp/threat.h, design doc
// "Who enemies attack: threat rules").
//
// Twice a second, on the host, for every actor being sent to guests that is in a fight
// with the party (the game has it attacking the host's character or another player's
// stand-in):
//  - what it lost in health since the last look is shared out: a guest's own hits are
//    known (npcs::applyHit), the rest is the host's (its character when it is attacking,
//    otherwise its companions, turrets and the like, counted in part);
//  - distance, sneaking, downed and line of sight to each player go into the rules;
//  - the rules name the player it should attack; when the game has it attacking someone
//    else, it is told (Actor.StartCombat with that player as preferred target).
//
// Every decision is logged ("aggro: ..."). INI: aggro_rules, aggro_order (0 = work out
// and log, tell nobody), aggro_sight, and the numbers.
//
// Game thread unless it says otherwise.
#include <cstdint>
#include <string>
#include <vector>

#include "npcs.h"
#include "settings.h"
#include "wp/types.h"

namespace wp::plugin::aggro {

void configure(const Settings& s);  // any thread
bool enabled();                     // any thread

// Host: `samples` are the actors just read for the guests, `own` the host's own avatar.
void update(NetId own, const std::vector<npcs::Sample>& samples);
// Host: `attacker` (a guest's avatar) took `fraction` of this actor's full health.
void noteHit(std::uint32_t enemyRef, NetId attacker, float fraction);
// Host: how many enemies the game has attacking this party member right now; -1 when it
// isn't known (the rules are off, or no look in the last two seconds).
int enemiesOn(NetId avatar);
// Session over.
void clear();

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::aggro
