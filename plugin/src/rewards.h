#pragma once
// Quest rewards belong to the whole party (Nick, Dec 20: "they each get the XP and any
// rewards"; Dec 22: "When the clear concord quest was turned in. I got the caps and 50
// fusion cells. The other player did not get those rewards").
//
// quests.h sets the same stage in every game, so what a stage's own script pays, every
// game pays its own player. The Dec 22 logs showed what that misses: Preston's caps and
// fusion cells are handed over by the talk itself (the line of dialogue that was spoken),
// not by the stage. Only the host had that talk. The guest's game reached the same stage
// and paid nothing.
//
// So what a player is handed is shared as what it is:
//  - Every game watches items that appear in its own player's inventory out of nowhere:
//    not out of a container or off a body, not picked up from the world, not put there
//    by this mod. That is what a script's AddItem looks like (caps are an item too).
//  - Such a hand-over counts as a reward when it comes during a talk (the dialogue menu
//    is open, or closed a moment ago), or a few seconds before or after one of our own
//    game's quests moves on by itself. Then the others are told (QuestReward in wp/messages.h).
//  - A game that hears of one waits a moment and gives its own player the same, less
//    what its own game handed over by itself in the meantime (a stage script that pays
//    in every game), and less what it already gave for the same reward on another
//    player's word (three players, two of them paid by their own games). So nobody is
//    paid twice.
//
// Not covered: a reward that is one particular object (a named weapon with its own
// parts moves into the inventory as that object and is not seen as a hand-over here);
// items a quest takes away; rewards from before a player joined. Quest XP is paid by the
// stage scripts (quests.h); kill XP by xp.h.
// INI quest_rewards. Log lines start "rewards:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::rewards {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)

// This mod is about to add `count` of `item` to our own player itself (a console
// "player.additem"): that is no reward of the game's. Any thread.
void ours(std::uint32_t item, std::uint32_t count);

struct Handed {
    std::uint32_t item = 0;
    std::uint32_t count = 0;
    std::uint32_t quest = 0;
};
// Session thread, every tick of a session: what our own player was handed as a reward
// since the last call. Also tells the game thread that a session runs.
std::vector<Handed> take();
// Game thread: another player was handed a reward (`who`: their name).
void heard(const QuestReward& r, const std::string& who);

void onFrame();  // game thread: sorts what our player got, gives what the others told
void clear();    // session over
std::vector<std::string> debugLines();

}  // namespace wp::plugin::rewards
