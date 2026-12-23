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
//  - The clock is the whole calendar: with the hour go the host's count of days passed and
//    its day, month and year, and a jump of the host's clock (a fast travel, a script)
//    and a new weather under the open sky are sent at once, not at the next five seconds.
//  - The host's weather is not shown where it is not the weather of the guest's own place
//    and moment: one that does harm (a radiation storm: its record casts a spell on who
//    stands under it) while the host has been indoors for over ten minutes, and one the
//    host saw in another weather region that the guest's own climate does not have. Then
//    the guest's own game decides its weather until the host's is its own again. The rads
//    of a storm are each game's own: the same storm record over every player does the
//    same harm to who stands under it, a player indoors takes none.
// INI: sync_weather, sync_time.
//
// Sleeping and waiting (party_sleep). The clock is the party's, so one player's sleep or
// wait passes no time by itself: the hours its own game counted are taken back, and the
// party is asked (TimeSkip). Lying down is the yes: once every player has slept or waited
// (any number of hours, inside two minutes), the first asker's hours pass on the host's
// clock and every clock follows. party_sleep = 0: one player is enough. What a sleep gives
// its sleeper (health, Well Rested) is its own game's and stays. Log lines start "world:".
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
void onFrame();                      // every frame: our own sleeps and waits, jumps of the host's sky and clock
bool takeSendNow();                  // any thread, host: the sky or clock jumped; sample() and send now
std::vector<float> takeSkips();      // any thread: hours our own character slept or waited since the last call
// A sleep or wait was asked for, passed or ran out (`who` asked first; `ours`: we did).
void onTimeSkip(const TimeSkip& t, const std::string& who, bool ours);
void afterLoad();                    // a save was loaded outside a session

}  // namespace wp::plugin::world_sync
