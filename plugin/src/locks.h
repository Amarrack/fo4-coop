#pragma once
// Locks: when the lock of a door, a gate, a safe, a container or a terminal is opened in
// one player's game (at a terminal, with a lockpick, with a key, by a quest script) or is
// locked again, every other game does the same to its own, so nobody stands in front of a
// gate that is locked only on their screen (Dec 22 test: the guest opened the Concord
// museum's security gate at its terminal; for the host it stayed "locked").
//
// Our side: twice a second the locks of the references loaded around our own character are
// read; one that changed since we last looked is told to the others. Their side: the same
// reference's lock is set the same way; one that isn't loaded in their game yet gets it
// when it loads. The host remembers the last state of each, for whoever joins later and
// for a guest coming out of a loading screen. INI sync_locks. Log lines start "locks:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::locks {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: the locks our game saw change since the last call.
std::vector<LockState> take();
// Game thread: a lock changed in another player's game (or it was so before we joined).
void apply(const LockState& l);
// Game thread, every frame: the locks around us, and others' changes waiting for their
// reference to load here.
void onFrame();
// Game thread: how this lock stands in our own game right now: 1 locked, 0 unlocked (or
// no lock on it at all), -1 our game can't tell (not loaded here). For the drift check
// (drift_check.h).
int stateHere(std::uint32_t ref);
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::locks
