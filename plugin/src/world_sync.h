#pragma once
// The host's sky and clock, and "can't die" for players in a session.
//
// Weather and time of day (second Steam test, Dec 16: a storm on one screen, sun on the
// other). The host's game decides both:
//  - Every five seconds the host sends the weather record now showing, its hour of the day
//    and its time scale (a WorldState message; a guest who joins later gets the last one).
//  - A guest whose own game shows another weather switches to the host's: at once the
//    first time, with the game's normal transition after that (console fw / sw), and at
//    once again when that has not taken after eight seconds. Its clock is set when it is
//    more than two game minutes off.
//  - Inside a building nobody's sky is touched: the host goes on sending the last weather
//    it had outside, and a guest switches only once it is out under the open sky again
//    (a building's own "weather" shown outside is a pink sky; test of 84a0802).
//  - When the session ends the guest's weather is given back to its own game.
// INI: sync_weather, sync_time.
//
// Dying (player_essential). A player who dies is sent to their last save by the game, and
// with no save, to the main menu: the session is over for them. So a player in a session
// can't die: at no health the character goes down (the game's own "essential" rule).
// What happens then (stay down, revive, party wipe) is party_life.h.
//
// Game thread unless it says otherwise.
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::world_sync {

void configure(const Settings& s);   // any thread
bool enabled();                      // any thread: weather or time is synced
WorldState sample();                 // host: what our sky and clock are now
void apply(const WorldState& host);  // guest: what the host's are
void sessionStarted(bool host);      // we host with a guest, or are in a host's session
void sessionEnded();
void afterLoad();                    // a save was loaded outside a session

}  // namespace wp::plugin::world_sync
