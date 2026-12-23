#pragma once
// Crimes and factions: the party shares one standing. A bounty one player earns with a
// town's guards (seen stealing, pickpocketing, trespassing, attacking someone), a faction
// that makes the player its enemy or throws them out, and two factions a quest sets at war
// or at peace are the same in every player's game, so a town never is hostile on one
// screen and friendly on another. Paying a bounty off clears it for everyone.
//
// Our side: once a second every faction's stance towards the player (the two flags the
// game keeps, and our character's crime gold with it) is read, every two seconds how the
// factions treat each other; what changed since the last look is told to the others.
// Their side: the same faction is set the same way. The host's game is the truth: it
// tells its whole table when the session starts (and again after it loads a save), the
// session keeps the latest word per faction for whoever joins later, and a guest that
// loads a save is set back to what it last heard. INI sync_crimes. Log lines start
// "crimes:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::crimes {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: are we the host, and what our game saw change.
void setHost(bool host);
std::vector<FactionState> take();
// Game thread: a bounty or a stance changed in another player's game (or stands so in the host's).
void apply(const FactionState& f);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::crimes
