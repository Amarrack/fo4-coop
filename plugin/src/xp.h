#pragma once
// Shared kill XP: whoever in the party kills an enemy, every player gets the kill XP.
//
// Every game already gives its own player the XP for a kill that player made. What was
// missing: an enemy a guest kills dies on the host by our script (Actor.Kill with no
// killer), and an enemy the host kills dies the same way on every guest's PC, so only
// one game paid out. Now, when one of the party made the kill, the other games name
// their own player as the killer in that Kill call, and each game pays its own player
// the kill XP its own rules give (level, difficulty, perks), with nothing sent as a
// number.
//
// The host decides what counts as a party kill: its own player's kills (the game's death
// event names the killer) and the actors a guest's hit finished. That is sent with the
// dead flag (ActorFlags::kPartyKill). Kills by anything else (a companion, a turret,
// another NPC) pay nobody, as in the game alone.
//
// Not shared here: location, lock, hacking and crafting XP (each PC finds its own places).
// Quest XP is shared by quests.h: every game sets the same stages and pays its own player. Kills outside a
// guest's loaded area (farther than npc_range) aren't paid to that guest.
// INI xp_share.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"

namespace RE {
class Actor;
}

namespace wp::plugin::xp {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)
bool enabled();

// Host, any thread: did one of the party kill it (our player, or a guest's hit)?
bool partyKill(std::uint32_t refForm);
// Host, game thread: a guest's hit finished this actor.
void notePartyKill(std::uint32_t refForm, const char* who);
// The killer to name when our script kills an actor: our own player when the kill was
// the party's and XP is shared, else none.
RE::Actor* creditFor(bool partyKill);

void onFrame();  // game thread: notes our XP going up, for the log
void clear();    // session over
std::vector<std::string> debugLines();

}  // namespace wp::plugin::xp
