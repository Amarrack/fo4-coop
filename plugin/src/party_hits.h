#pragma once
// Players never hurt each other (friendly_fire = 0), whatever the weapon.
//
// Dec 20 test: the host shot his friend's stand-in ten times, and the stand-in punched
// back. A stand-in on the host can be hit on purpose (standin_vulnerable: that is how the
// host's enemies hurt a guest), so the host's own bullets and fists landed on it too, and
// its AI answered them like any NPC would.
//
// Two guards, both off with friendly_fire = 1:
//  - A bullet one of the party fires that would land on one of the party (our character
//    or a stand-in) lands on nothing instead (shots.cpp, INI party_shots_pass): no damage,
//    no flinch, nothing for the hit actor's AI to answer.
//  - Health damage one of the party does to one of the party is given straight back and
//    the game's own reaction to it is skipped (this file, INI party_hits_guard): punches,
//    gun bashes, grenades, molotovs. The hook is the actor's HandleHealthDamage slot
//    (0x110 in CommonLibF4's numbering), on the Actor table and the player's table, each
//    checked through the game's type information before it is patched.
//
// Unproven in game: whether the game has already taken the health when HandleHealthDamage
// runs (the first calls on party members are logged with health before and after, so the
// next log says), and whether skipping its reaction is enough to keep a stand-in calm
// (Puppets::keepPeace still calls a fight off).
#include <cstdint>
#include <vector>

#include "settings.h"

namespace RE {
class Actor;
}

namespace wp::plugin::party_hits {

// Once, when the game's data is ready (game thread).
void install(const Settings& s);
// Every frame (game thread): the other players' stand-ins in our game now.
void setStandIns(const std::vector<RE::Actor*>& actors);
// Every frame: writes what the hook saw to the log.
void onFrame();
// Is this form id our character or one of the stand-ins? Any thread.
bool isPartyId(std::uint32_t formId);

}  // namespace wp::plugin::party_hits
