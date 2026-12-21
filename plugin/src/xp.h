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
// That was not enough (Dec 21 test: "We only get shared xp for kills if we both attack it").
// The logs showed why: the kill call often doesn't pay. On the host, a guest's last hit took
// the actor's health below zero and the game killed it on its own before our Kill call
// named the host as the killer; on a guest, Kill on a copy sometimes didn't take for
// seconds, or at all. So each game also tells the others what its own player was paid
// for each kill (KillXp: the host's id of the actor and the XP its game paid, read off
// the player's XP going up right after the death). A game that has not paid its own
// player for that actor 1.5 s later pays the same amount itself (Game.RewardPlayerXP,
// direct: the same number as the killer got), and names nobody in a later Kill call, so
// it is never paid twice. Kills far from a guest (outside its loaded area) are paid too.
//
// Not shared here: location, lock, hacking and crafting XP (each PC finds its own places).
// Quest XP is shared by quests.h: every game sets the same stages and pays its own player.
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
// The killer to name when our script kills actor `ourRef` (our id of it): our own player
// when the kill was the party's and XP is shared, else none. None too when our player was
// already paid for it (another player's word, see KillXp), so it is never paid twice.
RE::Actor* creditFor(bool partyKill, std::uint32_t ourRef);

// Whether we host the session (for the actor ids in KillXp). Any thread.
void setHost(bool weHost);
// Kill XP our own game paid, to tell the others (actor = the HOST's id). Any thread.
struct Paid {
    std::uint32_t actor = 0;
    std::uint16_t xp = 0;
};
std::vector<Paid> take();
// Game thread: another player's game paid `xp` kill XP for actor `hostRef` (the host's id).
void heard(std::uint32_t hostRef, std::uint16_t xp, const std::string& who);

void onFrame();  // game thread: notes our XP going up, tells the others, pays what they told
void clear();    // session over
std::vector<std::string> debugLines();

}  // namespace wp::plugin::xp
