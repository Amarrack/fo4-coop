#pragma once
// Who died where not every game was looking.
//
// The host's game runs the world, but only the part of it that it has loaded. A guest who
// goes off alone fights in its own game: the host's game never loads those raiders, so when
// the host walks in later they stand there alive, and the guest's copies get back up with
// them (the host's word counts for what it runs). The same the other way round: what the
// host kills while a guest is elsewhere is alive in the guest's own game until the host is
// next to it.
//
// So every game reports the deaths it sees happen to actors of the world itself (ids from
// the game's files; one the game made while playing has another id in every game) that no
// other game is running at that moment (ActorFate). The host keeps the list for the session
// and tells everyone, also who joins later. Every game kills its own copy of a listed actor
// when it has it loaded and alive, quietly and in nobody's name. A guest leaves an actor
// alone while another game runs it (then that game's word counts). What a body holds
// follows by the container rules (containers.h: where the host's game has nothing loaded,
// a guest's word is kept until the host gets there).
//
// A death comes off the list when the place has had time to refill (the game's
// iHoursToRespawnCell, in game hours since it was heard) or when the actor would not die
// (it can't in that game); the host then tells everyone it lives.
//
// Only deaths seen happen in the session count: a body a save already had says nothing
// about the other players' worlds.
//
// INI sync_fates. Log lines start "fates:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::fates {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session
// Session thread, every tick of a session: the deaths (and, host only, the "lives again")
// our own game has to tell since the last call.
std::vector<ActorFate> take();
// Game thread: another game's word.
void apply(const ActorFate& f);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::fates
