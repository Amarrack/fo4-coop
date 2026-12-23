#pragma once
// Quest progress belongs to the whole party (Nick, Dec 20: "if a quest completes for one
// player it completes for all and they each get the XP and any rewards").
//
//  - Every frame our game's quests are looked at: a new stage, an objective shown, done or
//    failed, a quest completed. Each such change of our own game is reported to the host.
//  - The host keeps the session's record, passes each change on once and tells it to
//    whoever joins later (QuestProgress in wp/messages.h).
//  - A player who hears of one does the same in their own game: the stage is set with
//    "setstage" (the way the game itself and the console set one), so the stage's own
//    script runs there too and pays that game's player what it pays: the quest's XP when
//    it completes, reward items, caps. Nothing is sent as a number, so perks, level and
//    difficulty count the way the game counts them. Objectives and completions are set
//    through the quest's own script functions (SetObjectiveCompleted, CompleteQuest...).
//  - A stage our game is already at or past is left alone (stages only go forward here),
//    and what our game does because the party told it to is not reported back.
//
// Which quests: those the player can see in the Pip-Boy (a name or objectives), minus
// quest_skip (the intro, which intro_skip.h handles, and companions' quests, which stay
// the host's). INI quest_sync, quest_objectives, quest_catch_up, quest_skip.
// Log lines start "quests:".
//
// What a talk hands a player (not a stage's script) is shared by rewards.h.
//
// Not covered yet: the design's "only players near enough get the reward" (everyone in
// the session gets it); quest failure as a whole; a major-choice vote. A guest's own
// quest scripts still run in its game; what they change is reported like anything else.
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::quests {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)

struct Change {
    std::uint32_t quest = 0;
    QuestChange   what = QuestChange::Stage;
    std::uint16_t value = 0;
};
// Session thread, every tick of a session: what changed in our own game since the last
// call. Also tells the game thread that a session runs (the first look only notes how
// things stand).
std::vector<Change> take();
// Game thread: another player's quest moved on (`who`: their name; empty = the host's
// record from before we joined).
void apply(const QuestProgress& q, const std::string& who);
// Game thread, every frame: looks for changes, and runs what the party told us.
void onFrame();
// Game thread: a save was loaded; how things stand is noted again before anything counts.
void afterLoad();
// The session is over (game thread).
void clear();

// Game thread: the quest of our own game that last moved on by itself (not because the
// party told it to), if that was within `within` of now; else 0. rewards.h uses it to
// tell a quest's reward from other things that land in the inventory.
std::uint32_t ownChange(std::chrono::milliseconds within);

// Game thread: how far each quest the party shares is in our own game, and one of them by
// its record (false: not a quest we share). For the drift check (drift_check.h).
struct Standing {
    std::uint32_t quest = 0;
    std::uint16_t stage = 0;
    bool          completed = false;
};
std::vector<Standing> standings();
bool standing(std::uint32_t quest, Standing& out);
std::vector<std::string> debugLines();

}  // namespace wp::plugin::quests
