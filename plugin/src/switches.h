#pragma once
// Traps, turrets and what terminals switch: the small things of the world that one
// player's game changes and every other game has to change the same way. Locks and doors
// have their own modules (locks.h, doors.h); this one covers the rest:
//
//  - Uses (sync_uses): our character uses a switch, a button, a lever, a valve or a piece of
//    a trap (disarming a tripwire, a pressure plate, a laser trip). The others' games have
//    our stand-in use theirs, so the trap's or the switch's own script runs there too.
//  - Mines (sync_mines): a mine lying in the world that our game sees picked up or blown up
//    is told; the others take theirs away, with its explosion when ours went off.
//  - Fixtures (sync_fixtures): something a terminal or a script switches on or off in our
//    game (a laser grid, a force field, a light, a wall that opens) is switched the same
//    way in the others'.
//  - Turrets and robots (sync_actor_switches): one switched off or on again, one whose
//    targeting was changed (it attacks everyone), one that was self-destructed while we sat
//    at a terminal: the same in every game. The host's game runs every turret, so what a
//    guest does at a terminal has to reach it.
//
// Our side: a few times a second what is loaded around our own character is read; what
// changed since we last looked is told. The first look at anything is how the game laid it
// out: no news. Their side: the same reference gets the same change; one that isn't loaded
// there yet gets it when it loads. The host remembers how each stands, for whoever joins
// later and for a guest coming out of a loading screen. Log lines start "switches:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::switches {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool weHost);           // any thread
// Session thread, every tick of a session: what our game saw switched since the last call.
std::vector<WorldSwitch> take();
// Game thread: something was switched in another player's game (or it was so before we joined).
void apply(const WorldSwitch& s);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::switches
