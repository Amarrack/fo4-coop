#pragma once
// Thrown grenades and laid mines, the same for every player.
//
// Dec 21 test (both logs): the friend threw a grenade; in the host's game his stand-in
// played the throw and the game launched a grenade of its own from the stand-in's hand,
// with the stand-in's aim, not the player's. It came down 28 m from where the real one
// did (next to the host and Dogmeat) and went off there. A second throw launched nothing
// at all in the host's game. So the two games showed two different explosions, and each
// killed what stood near its own.
//
// The rule now: the thrower's game is the only one that flies a grenade.
//  - The thrower's game follows its own grenade or mine from the moment it leaves the
//    hand: where it is, many times a second while it moves, where it comes to lie, and
//    how it ends (it blew up there, or it was picked up again).
//  - The grenade a stand-in launches by itself is taken out of the game at once and its
//    explosion is taken off it, so it can never go off somewhere else.
//  - Every other game shows a copy of the grenade (the item's own model) gliding through
//    the reported places, and when the thrower's blows up, sets off the same explosion at
//    the same spot: the flash, the sound, the push on bodies and loose things.
//  - What the explosion does to enemies is the thrower's game's word, like a bullet's: a
//    guest's kills and hits go to the host as its hits (npcs.h), the host's are simply
//    the host's. The copy of the explosion in the other games is for show: the health it
//    takes there is given straight back (party_hits.h), so nothing is hurt twice and
//    nothing dies in one game only.
//
// INI sync_throws, standin_grenade_defuse. Log lines start "throws:".
//
// Not covered: mines and grenades that lay in the world before anyone threw them, and
// grenades thrown by enemies (those are the host's NPCs' attacks).
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::throwables {

void configure(const Settings& s);  // any thread
bool enabled();                     // any thread
// Should a stand-in's own grenade lose its explosion? Any thread (the projectile hooks).
bool defuse();

// From the projectile hooks, any thread. Our own character's grenade or mine left the hand.
void ownLaunched(std::uint32_t ref, std::uint32_t projectile, std::uint32_t weapon, std::uint32_t explosion);
// A stand-in's game-made grenade appeared: it is removed on the next frame.
void standInLaunched(std::uint32_t ref);

// Game thread, every frame.
void onFrame();
// Session thread, every tick of a session: what there is to tell about our own throws.
std::vector<Thrown> take();
// Game thread: another player's throw.
void apply(const Thrown& t);
// Is this reference one of our copies of someone's grenade? Game thread. (objects.h
// leaves those alone: they are not loose items of the world.)
bool isCopy(std::uint32_t ref);
// The session is over (game thread).
void clear();

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::throwables
