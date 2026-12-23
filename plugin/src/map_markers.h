#pragma once
// Places on the map: a map marker that becomes known in one player's game (it shows on the
// Pip-Boy map) or can be fast travelled to is marked the same way in every other game, so
// a place one player finds is on everyone's map and everyone can fast travel there. What
// each player's save already had when the session began is shared too, and the host keeps
// the party's whole map for whoever joins later and for a guest coming out of a loading
// screen (a save loaded there may know fewer places).
//
// Our side: every two seconds the map markers our game knows are read; what the party does
// not have yet is told. Their side: the same marker gets the same marks, by the game's own
// script call first (ObjectReference.AddToMap, so it is in the save as the game's own
// discovery would be) and directly when that has not taken after a moment.
// INI sync_map_markers. Log lines start "map:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::map_markers {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: places our game knows that the party did not
// (at most one message's worth a call).
std::vector<MarkerState> take();
// Game thread: places another player's game knows (`who`: that player's name, empty for
// what was known before we joined).
void apply(const MapMarkers& m, const std::string& who);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::map_markers
