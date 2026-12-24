#pragma once
// Lingering hazards: the fire a molotov leaves, burning oil, a cloud of gas, radiation left
// by a weapon. In the game each of these is a "hazard": a reference made on the spot that
// hurts whoever stands in it until its time is up. Every game makes its own, so a fire
// could burn in one game and not in the other (the explosion that lays it was not copied,
// an enemy's molotov landed elsewhere, a trap went off for one player only).
//
// Rule: what one game sees appear, every game has.
//  - Each game looks at the hazards around its own character a few times a second. One
//    that is new (made while playing, seconds old) and that this mod did not place itself
//    is told to the others: its record, the place, how wide it is and how long it has left
//    (the wire message is HazardSpawn).
//  - A game that hears of one and has nothing of that record within reach of that place
//    puts the same record there through the engine and gives it the time it has left.
//    A game that already has one (the copied explosion laid it there too) does nothing.
//  - Each game lets its own burn out by its own clock, and each game's fire hurts that
//    game's own character: standing in a friend's fire burns, as it does in the game.
//  - Enemies: the host's game decides their health, so the host's own copy of the fire is
//    what burns them. A guest's word for what its own fire took off an enemy standing in
//    the host's copy is left out (it would count twice), unless it says the enemy died.
//
// Hazards the world was built with (a radiation puddle in a crater, a gas leak) have the
// same id in every game and are not told.
//
// INI sync_hazards. Log lines start "hazards:".
//
// Unproven in game: that hazards are listed in their cell like other references, that the
// engine makes a working hazard from the record alone (it does for explosions), and that
// the time left can be set on it.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace RE {
class Actor;
}

namespace wp::plugin::hazards {

void configure(const Settings& s);  // any thread
// Game thread, every frame.
void onFrame();
// Session thread, every tick of a session: hazards our game saw appear.
std::vector<HazardSpawn> take();
// Game thread: another game saw one appear.
void apply(const HazardSpawn& h);
// Whether we host the session. Any thread.
void setHost(bool weHost);
// Host, game thread: does this actor stand in our copy of a hazard another player's game
// told us about? (npcs.h leaves that player's word for the burn out.)
bool inOthersHazard(RE::Actor* actor);
// The session is over (game thread).
void clear();
// Lines for the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::hazards
