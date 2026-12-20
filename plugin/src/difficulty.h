#pragma once
// The host's difficulty owns the session (Nick's rule, Dec 13): a guest's game is switched
// to it for the session, Survival included with all its rules (no fast travel, saving only
// in beds, needs), and put back to the guest's own difficulty when the session ends.
//
// The switch is the game's own: the same function the Settings menu calls once the player
// says Yes to "switch to Survival?" (Address Library id 2233057 on 1.11.240). It stores
// the difficulty, writes it to the game's settings and tells the game's scripts
// (OnDifficultyChanged), which is how Survival's own quest starts its rules. Before the
// first call the function is checked to be the one that writes the difficulty the game
// reads back (GetDifficultyLevel); on any other game build it is left alone, and fast
// travel is switched off by script instead when the host plays on Survival.
//
// Steam test of Dec 20: the host was on Survival, the guest on Very Hard; the guest fast
// traveled from Red Rocket to Sanctuary and the loading screen never ended. On Survival
// the game itself refuses fast travel, so forcing the difficulty also keeps a guest from
// travelling away from the party.
//
// INI force_difficulty, restore_difficulty. Log lines start "difficulty:".
#include <cstdint>

#include "settings.h"

namespace wp::plugin::difficulty {

void configure(const Settings& s);  // any thread

// Game thread, every frame while we are a guest in a session: keeps our game on the
// host's difficulty (`host`, 0..4 or 6). The first switch remembers our own; if the
// player changes it in the Settings menu during the session, it is put back.
void keepHosts(std::uint8_t host);
// Game thread: the session ended (or we are no longer a guest): our own difficulty and
// fast travel come back.
void sessionEnded();

// Game thread: the difficulty our game plays on now (0..4, 6 Survival), 255 unknown.
std::uint8_t current();
// For the F6 window: whether our game was switched for this session, and from what.
bool switched();
std::uint8_t ownBefore();

}  // namespace wp::plugin::difficulty
