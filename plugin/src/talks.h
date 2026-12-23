#pragma once
// Conversations. Before this, a player talking to an NPC was a stand-in standing in front
// of it and nothing more: the others could walk up and start their own talk with the same
// NPC, the host's game let the NPC wander off in the middle of a guest's talk, and what a
// choice changed outside the quest log stayed in the talker's game.
//
// What happens now:
//  - Our own talk: while the dialogue menu is up, the others are told that we talk and to
//    whom (the game's topic manager knows who speaks with our character), again every two
//    seconds, and once more when it ends (StoryEvent TalkBegan / TalkEnded).
//  - Another player's talk: a line on screen says who talks to whom. Our own copy of that
//    NPC can't be talked to meanwhile ("X is talking to them"): one player per NPC, as
//    with furniture (furniture.h keeps the block and lifts it after a load). The host's
//    game, which runs the NPC for everyone, keeps it standing where it is for as long as
//    the talk lasts (Actor.SetRestrained), so it doesn't walk off on a guest who is
//    talking to it. A talk nobody ended (its player left, crashed) runs out by itself.
//  - What a choice changes: quest stages are shared by quests.h and what the talk hands
//    over by rewards.h. The third thing talks set are the game's global variables (prices
//    agreed, favours owed, which answer was given). Every game watches its own; one that
//    changes during our own talk, or a few seconds after it, is told to the others, and
//    their games set theirs the same (StoryEvent WorldValue). The host remembers them for
//    whoever joins later. The clock's variables and those in talk_value_skip are never told.
//
// Not covered: the others hearing the lines of a talk they are not in; what a talk changes
// in an actor's factions or stats by script without a quest stage or a global variable.
// INI sync_talks, talk_lock, talk_hold, talk_notice, talk_world_values, talk_value_skip.
// Log lines start "talks:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::talks {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)
void afterLoad();                    // a save was loaded (any thread): NPCs it kept held are let go
void setHost(bool host);             // session thread, every tick
// Session thread, every tick of a session: our own talk and what it changed, since the last call.
std::vector<StoryEvent> take();
// Game thread: another player's talk began, goes on or ended, or changed a global variable
// (`who`: their name; empty for what was so before we joined).
void apply(const StoryEvent& e, const std::string& who);
void onFrame();  // game thread
void clear();    // session over (game thread)

}  // namespace wp::plugin::talks
