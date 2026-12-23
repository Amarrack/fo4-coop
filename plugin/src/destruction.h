#pragma once
// Things that break: an explosive barrel, a car, a gas pump, a fusion box... When a player
// shoots one, it goes through the game's destruction stages: it catches fire, burns down
// and blows up, leaving a wreck. Without this only the game of the player who shot it saw
// any of that; everyone else still had a whole barrel standing there.
//
// Our side: the breakable things loaded within ~50 m of our own character are watched
// (the game's own GetCurrentDestructionStage, a few per tick: every 2 s each, quicker for
// one that is already burning or whose health just changed). Each new stage goes to the
// others. Their side: the game's own DamageObject is called on the same reference, a
// fifth of its health at a time, until it is at least as far: so it catches fire, burns
// and explodes with the game's own effects, sound and damage. One that isn't loaded there
// yet gets it when it loads. The host remembers the highest stage of each, for whoever
// joins later. Stages only go up. INI sync_destruction. Log lines start "destruction:".
//
// Explosions of grenades and mines are not this (throwables.h), nor missiles: they come with the shots
// (shots.h), which are not shared yet.
#include <cstdint>
#include <utility>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::destruction {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: stages our own game reached since the last call.
std::vector<Destruction> take();
// Game thread: another player's game reached a stage (or it was so before we joined).
void apply(const Destruction& d);
// Game thread, every frame.
void onFrame();
// Game thread: the stage our own game last read for this thing, -1 when it is not watched
// here (not loaded, out of range, never read). And every watched thing with its stage. For
// the drift check (drift_check.h).
int stageHere(std::uint32_t ref);
std::vector<std::pair<std::uint32_t, std::uint8_t>> stagesHere();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::destruction
