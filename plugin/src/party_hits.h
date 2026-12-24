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
// Dec 21 test: the health is already taken when HandleHealthDamage runs ("health 98 -> 130"
// after giving 32 back), so giving back works for a hit the victim survives.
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
// Game thread. An explosion is set off at this place in our game for show only (another
// player's grenade: throwables.h). For the next second and a half, health that anyone
// within 25 m loses to no attacker or to a stand-in is given straight back: the
// thrower's own game says what the grenade really did. Our own character is left out with
// friendly_fire = 1.
// On the host (setHost) only the party is given its health back: what the blast takes off
// anyone else counts, because the host's game decides every enemy's health and works the
// blast out itself. A kill by it is the party's kill (xp.h).
void noteBlast(float x, float y, float z);
// Game thread. The same for what another player's hit set off (an explosive bullet, a
// missile: combat_fx.h), but for show on the host too and only `meters` around it, for a
// little under a second: that player's own game says what its shot took off whom, blast
// included, and the host takes its word as for any other hit of a guest's.
void noteShowBlast(float x, float y, float z, float meters);
// Whether we host the session. Any thread.
void setHost(bool weHost);
// Does another player's grenade going off in our game hurt enemies for real (we host)?
bool blastCounts();
// Host, any thread: is this actor inside such a blast right now? The thrower's own word
// for what the grenade took off it is then left out (npcs::applyHit), or it would count twice.
bool inCountingBlast(RE::Actor* actor);
// How many health losses to such a blast were kept. Any thread.
std::uint64_t blastKept();
// How many such losses were given back so far. Any thread.
std::uint64_t blastGivenBack();
// While one of these lives on a thread, health the mod itself takes off an actor on that
// thread is real and is never given back as part of such an explosion: a hit another
// player's game reported (the thrower's grenade above all), the host's health for a copy,
// a death carried over. Dec 22 test: the thrower's own hit reached the host in the same
// moment as the explosion, had no attacker either, and was given back ("health 20 -> 20"),
// so the enemy the grenade killed for its thrower lived on for the host.
// Game thread. This actor is being killed because another game says it died: for the next
// three seconds nothing it loses is given back, whichever thread the kill lands on (a
// script's Kill runs later, on the script engine's thread).
void noteDying(std::uint32_t formId);
struct RealDamage {
    RealDamage();
    ~RealDamage();
    RealDamage(const RealDamage&) = delete;
    RealDamage& operator=(const RealDamage&) = delete;
};

}  // namespace wp::plugin::party_hits
