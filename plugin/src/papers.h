#pragma once
// Holotapes and notes belong to the whole party, like magazines (collectibles.h): the story
// they tell, the quest they start and the place they put on the map are for everyone (the
// wire message is Paper).
//
//  - Found. Our own character getting a holotape (a NOTE record: a voice tape, a scene, a
//    terminal tape or a game) or a note (a BOOK record that is not a magazine), from the
//    ground, out of a container or handed over by a quest, is reported to the host. The
//    host keeps the party's list for the session and tells every player; whoever joins later
//    gets all of it. At the start of a session what each player already carries counts too.
//  - A player who hears of one gets a copy of their own ("player.additem"), unless they
//    carry it already, so everyone can listen to it or read it in their own Pip-Boy. The
//    world's copy someone picked up travels with the record and every other game switches
//    its own copy off, so it is not lying there a second time.
//  - Played. A holotape our character plays for the first time this session (the game's own
//    "is this holotape playing" and its "has been played" mark, looked at once a second) is
//    told to the party: a line on screen says who is listening to what, and the tape is
//    marked as played in every game. With holotape_listen_together = 1 (Nick, Dec 15: "one
//    player can play a holotape for everyone nearby") a voice or scene tape also starts
//    playing for every player whose game has the listener's stand-in in its world, so the
//    party hears it together and the tape's own scripts run in every game. Tapes that open
//    a terminal or a game stay with the player who loaded them.
//  - What a holotape or note sets off in the game it was played or read in (a quest stage,
//    an objective, a map marker) reaches the others through quests.h and map_markers.h; this
//    makes sure everyone also holds the thing itself.
//
// Not covered: the moment a note (a BOOK) is read is not seen, only that it was picked up;
// a holotape or note a quest takes away again stays with the players who got a copy.
// INI share_papers, paper_news, holotape_listen_together, paper_skip. Log lines start "papers:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::papers {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)

struct Found {
    std::uint32_t item = 0;
    PaperWhat     what = PaperWhat::Found;
    bool          before = false;    // our save had it before the session
    std::uint32_t ref = 0;           // the world's copy it was picked up from, 0 = none
};
// Session thread, every tick of a session: what our own character found or played since the
// last call.
std::vector<Found> take();
// Game thread, once per session: what our own character already carries.
void reportOwn();
// Game thread: another player found or played it (`who`: their name, empty = before we
// joined or before the session).
void apply(const Paper& p, const std::string& who);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::papers
