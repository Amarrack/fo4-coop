#pragma once
// What shows on a player's character besides how it moves: its light, the chems at work in
// it, and slowed time (the wire message is PlayerFx).
//
//  - Light (INI sync_light, light_form). Our own character's light is read four times a
//    second (the Pip-Boy light, which is also the power armor headlamp and the mining
//    helmet's lamp: the game has one switch for all three). On every other PC a light of
//    record light_form (the game's own Pip-Boy light) is placed at that player's stand-in
//    and kept at its chest every frame, and taken away when the light goes off, the stand-in
//    goes, or the session ends. A stand-in is an NPC, and the game only gives its own
//    player a Pip-Boy light, so the light is a reference of its own that follows the body.
//  - Chems (INI sync_chems). The chems, drinks and food whose effects are running on our own
//    character are told whenever the list changes. On every other PC that player's stand-in
//    takes the same item (the game's own "use item"), so it gets the same resistances (what
//    hits it there is what its player is hurt by) and whatever the game shows on a body that
//    took it. Items that slow time or do harm are left out: time is handled below, and harm
//    done to a stand-in would be passed on to its player a second time.
//  - Slowed time (INI chem_slow_time, sync_slow_time). Jet slows one game to 30%: that
//    player's game would fall behind everyone else's. Nick (Dec 23): "We need to make sure
//    jet doesn't slow down time". So in a session a chem never slows time (chem_slow_time
//    = 0, the default): while a slow-time effect runs on our own character the game clock is
//    put back to x1 every frame, like the VATS time guard does; the chem's other effects
//    stay. With chem_slow_time = 1 time is slowed as in single player, and with
//    sync_slow_time for the whole party: every game runs at the slowest player's speed
//    while it lasts.
//
// Log lines start "fx:".
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::fx {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: our own character's state when it changed since
// the last call (and once at the start).
std::optional<PlayerFx> take();
// Game thread: another player's state (or how it stood before we joined).
void apply(const PlayerFx& fx);
// Game thread: that player left; its light goes and its slowed time no longer counts.
void playerLeft(PlayerId id);
// Game thread, every frame.
void onFrame();
// The speed the party's slowed time puts our game at right now; 1 = not slowed. Game thread.
// (For vats.h, whose time guard must not undo it.)
float partySlow();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::fx
