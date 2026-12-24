#pragma once
// Games that drifted apart are noticed and put right, without a reload.
//
// Everything shared is told once, when it happens. If that one telling goes wrong in one
// game (the thing was not loaded there, the game refused the call, two changes crossed),
// the games disagree from then on: an enemy alive on one screen and dead on the other, a
// door shut for one player only, a barrel that blew up in one game.
//
// So a guest's game looks around its own character every few seconds: the doors and lids,
// the locks, the things that break, the items lying about, the actors, and a few of the
// party's quests. How each stands (and has stood for a moment, so nothing that is just
// changing) goes to the host. The host's game looks at the same things in its own world
// and the session compares (wp/drift.h): what stood differently twice in a row comes back
// as a fix, and the guest's game does to its own what the host's says, through the same
// code that does it when the change is told the first time. The host's game is the truth.
//
// One-way kinds: a thing is only broken further, never mended; an item the guest still
// sees is switched off, one it lacks is not made anew; a quest only moves forward, and
// only one that moved on in someone's game during this session (how far each player's
// save was before is left alone).
//
// INI drift_check, drift_check_seconds, drift_check_max, drift_check_range,
// drift_check_kinds. Log lines start "drift:". Game thread unless it says otherwise.
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::drift_check {

void configure(const Settings& s);            // any thread
// Session thread, every tick: are we a guest in a session, or the host of one.
void setRole(bool guest, bool host);
// Guest, session thread: what our game saw at its last look, for the host. Empty between looks.
std::vector<StateEntry> take();
// Host: a guest told how things stand in its game; ours looks at the same things.
void look(PlayerId guest, const StateCheck& said);
struct Answer {
    PlayerId                guest = kNoPlayer;
    StateCheck              said;
    std::vector<StateEntry> ours;
};
// Host, session thread: the looks our game has finished, for HostSession::answerStateCheck.
std::vector<Answer> takeAnswers();
// Guest: the host's game has these differently; ours is put right. `we`: our player id.
void fix(const StateFix& f, PlayerId we);
// Every frame.
void onFrame();
// The session is over.
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::drift_check
