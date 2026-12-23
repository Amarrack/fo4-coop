#pragma once
// Party vote before a story choice that cannot be undone (design doc, "Story-locking
// choices get a vote"; Nick, Dec 15: the host breaks a tie, and a time limit).
//
// What counts as such a choice: a quest stage that shuts a faction out for good, or that
// lets the step that does so happen. The list is in the INI (vote_choices); the built-in
// one was read out of the game's own quest scripts (which stage makes a faction the
// player's enemy, and what sets that stage):
//   InstMassFusion 30   stepping into the Institute's relay to Mass Fusion (after the
//                       game's own warning): the Brotherhood becomes an enemy
//   BoS303 20           the Brotherhood's flight to Mass Fusion becomes available;
//                       taking off makes the Institute an enemy
//   BoS302B 30          Kells' order to wipe out the Railroad is accepted
//   RRKickOut 100       turning on the Railroad (Father's order in Inst306, or telling
//                       Desdemona so)
//   RR201 780           the weapons for the synth uprising are handed over; the fight that
//                       follows makes the Institute an enemy
//   MinDestBoS 300      the Minutemen's artillery is ordered to fire on the Prydwen
//
// How: the game sets a quest stage in three places (a Papyrus script, the console, a
// dialogue line or scene phase with a stage of its own); each of them calls the same
// function, and those three calls are ours (hooked at plugin load, bytes checked first,
// game 1.11.240 only; anything unexpected and the hooks are left out, which means no vote).
//  - In a session with at least two players, a stage on the list is not set: the game
//    is told "not done", our game asks the host for a vote, and everyone gets a panel
//    with the question, the count and the time left. Yes and no are keys (INI
//    vote_key_yes / vote_key_no, F7 / F8) and buttons in the Co-op window.
//  - The host counts (core: wp/vote.h). Yes: the game that held the stage sets it now, its
//    script runs as if nothing had happened, and quest sync carries it to everyone. No:
//    the stage stays unset. Whatever asked can ask again after vote_retry_seconds, and the
//    Co-op window lists what is held, with a button to call the vote again.
//  - Choices of one "group" (Mass Fusion from either side...) are decided together: a yes
//    to one lets the stages that follow from it through without a second vote
//    (BoS302B 30 itself sets RRKickOut 100).
//  - A stage the party's record tells our game to set (quests.h) is never held.
//  - Outside a session nothing is held. What a session left held can be carried out from
//    the Co-op window; a loaded save forgets it.
//
// Not covered: choices made by killing (shooting a faction's people still turns it
// hostile at once, that is the game's own rule), and the DLCs' endings (add their stages
// to vote_choices). Log lines start "votes:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::votes {

void configure(const Settings& s);                  // any thread
void install(std::uint32_t gameVersionPacked);      // once, at plugin load
bool ready();                                       // the hooks are in

// Session thread, every tick of a session.
void setSession(bool host, PlayerId me, int players);
struct Out {
    struct Ask { std::uint32_t quest = 0; std::uint16_t stage = 0; };
    struct Cast { std::uint32_t id = 0; bool yes = false; };
    std::vector<Ask>  asks;
    std::vector<Cast> casts;
};
Out take();
// Session thread: a step of a vote, as the host tells it. `asker`: their name.
void apply(const PartyVote& v, const std::string& asker);

// Game thread: the party's record tells our game to set this stage; it is not held.
void allow(std::uint32_t quest, std::uint16_t stage);
void onFrame();      // game thread, every frame
void afterLoad();    // game thread: a save was loaded
void clear();        // the session is over

// For drawing (any thread).
struct Panel {
    bool          open = false;
    std::uint32_t id = 0;
    std::string   asker, text;
    int           yes = 0, no = 0, secondsLeft = 0;
    int           mine = -1;  // -1 not answered, 0 no, 1 yes
    bool          host = false;
    std::string   keyYes, keyNo;
    std::string   result;     // the last vote's outcome, shown for a few seconds after it
};
Panel panel();
void answer(bool yes);        // a button in the Co-op window
struct Held {
    std::uint32_t quest = 0;
    std::uint16_t stage = 0;
    std::string   text;
    std::string   state;      // "waiting for the host", "vote running", "the party said no"
    bool          canAsk = false;
};
std::vector<Held> held();
// Co-op window: call the vote on a held choice again (in a session), or carry it out
// (no session, so nobody to ask).
void askAgain(std::uint32_t quest, std::uint16_t stage);
bool inSession();

std::vector<std::string> debugLines();

}  // namespace wp::plugin::votes
