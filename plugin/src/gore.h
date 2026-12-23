#pragma once
// Dismemberment: a head, an arm or a leg shot, cut or blown off an actor in one player's
// game comes off in every game (the wire message is LimbsOff).
//
// Each game deals its own hits to its own copy of an enemy, and whether a limb comes off is
// a roll of the dice in each game. So a raider could lie headless on one screen and whole
// on the other. The rule here is the simple one that can't be undone anyway: a limb that
// is off in any player's game is off in every game.
//
// Our side: the actors around our own character are watched. One that lost health, died a
// moment ago or lies dead nearby is asked which of its body parts are off (the game's own
// script call Actor.IsDismembered, the only way the game tells); what is off and was not
// before is told to the others, by the HOST's id of the actor. Their side: the same body
// parts are taken off their own copy with the game's own Actor.Dismember, forced, so the
// body part's own odds don't matter. The host keeps the sum per actor for whoever joins
// later or comes out of a loading screen; a copy that isn't loaded yet gets it when it is.
//
// The game numbers body parts 0..25 (0 torso, 1 head, 6-9 arms, 10-15 legs ...); a limb's
// bit in LimbsOff is that number. INI sync_gore. Log lines start "gore:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::gore {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session
// Session thread, every tick of a session: limbs our game saw come off since the last call
// (`actor` is the host's id).
std::vector<LimbsOff> take();
// Game thread: limbs came off in another player's game (or had before we joined).
void apply(const LimbsOff& l);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::gore
