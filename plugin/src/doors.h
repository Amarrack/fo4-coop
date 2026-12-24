#pragma once
// Doors and lids: when a player opens or closes something in the world that swings open
// (a door, a fridge, a cooler, a box with a lid, a locker), every other game does the same
// to its own, so everyone sees it open and nobody walks into a door that is shut only on
// their screen.
//
// Our side: the game announces every activation; when our own character activates a door
// or a container, we watch that reference and send each change of its open state (open /
// closed) until it has been shut for a few seconds. Load doors (the ones that take you to
// another area) are left out. Their side: the game's own "set open state" is called on the
// same reference, with its animation; one that isn't loaded in their game yet gets it when
// it loads (without the animation). The host remembers the last state of each, for whoever
// joins later. INI sync_doors. Log lines start "doors:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::doors {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: what our own character opened or closed since
// the last call.
std::vector<OpenState> take();
// Game thread: another player opened or closed something (or it was so before we joined).
void apply(const OpenState& o);
// Game thread, every frame: our watched references, and others' changes waiting for their
// reference to load here.
void onFrame();
// Game thread: how this door or lid stands in our own game right now: 1 open (or opening),
// 0 closed (or closing), -1 our game can't tell (not loaded here, a load door, nothing
// that opens and closes). For the drift check (drift_check.h).
int stateHere(std::uint32_t ref);
// The session is over (game thread).
void clear();
// For settlements.h (switches, powered doors and gates that were built have another id in
// every game, so they are named there). Game thread.
// 1 open or on, 0 closed or off, -1: it has no open and close of its own.
int  openStateOf(RE::TESObjectREFR* ref);
// The game's own "set open state" on a loaded reference, with its animation. False: it has none.
bool setOpenState(RE::TESObjectREFR* ref, bool open);

}  // namespace wp::plugin::doors
