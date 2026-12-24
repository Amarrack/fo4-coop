#pragma once
// What happens to a player's character in a fight, and what its perks and its weapon set
// off, shown in every game (the wire message is CombatFx).
//
//  - Stagger (INI sync_stagger). When our own character is staggered (a Super Mutant's
//    swing, a blast nearby) the game sets a direction and a strength on its animation and
//    sends it the event 'staggerStart'. The event alone, replayed on a stand-in, staggers
//    it the wrong way or not at all, so it is no longer sent as a bare animation event:
//    direction and strength travel with it, and the stand-in is given both before the event.
//  - Knockdown (INI sync_knockdown, knockdown_seconds). When our own character is knocked
//    off its feet (the game's knock state leaves "normal"), the others let their stand-in of
//    us fall limp through the game's own push (ObjectReference.PushActorAway) and stop
//    placing it; when we get up, the stand-in is given a moment to stand up and is placed
//    again. A stand-in never lies longer than knockdown_seconds.
//  - Perks (INI sync_perk_fx).
//      Bloody Mess: when our character holds the perk and a body it fought loses three or
//      more parts at once, the others are told, and their copy of the body bursts the same
//      way (Actor.Dismember with the perk's own flag) instead of losing limbs cleanly.
//      Idiot Savant: when the rank 3 bonus starts on our character (the game's own effect
//      on it), the others get a line on screen. Ranks 1 and 2 leave nothing to see in the
//      game's data when they go off, so they are not shown.
//      Mysterious Stranger: when he turns up in our game, the others get a line on screen;
//      a guest's own Stranger is left alone by the rule that hides actors only a guest's
//      game has (keepLocal), so he can do his job. The host's Stranger is one of the host's
//      actors and is shown to guests like any other.
//      Ricochet and the perks that change damage are status.h's job (the host's stand-in of
//      a player holds them).
//  - Weapon hits (INI sync_weapon_fx, weapon_fx_host, standin_blast_defuse). Legendary and
//    special weapons do more than damage: explosive bullets and missiles go off, incendiary
//    ones set the target burning, cryo ones freeze it. The damage is already the shooter's
//    word (a guest's hits are told to the host as health). What was missing is the rest:
//      Explosions: every shot of our own character that lands and carries an explosion is
//      told with the place; the others set the same explosion off there for show
//      (party_hits::noteShowBlast). The copy of the shot their game fires for our stand-in
//      loses its explosion (shots.cpp), or it would go off twice and somewhere else.
//      Effects on the target: after our character's hit, the actor it hit (or anyone within
//      reach of a melee swing) is watched for a moment; every spell or enchantment of ours
//      that newly runs on it is told. The others show its hit shader on their copy for as
//      long as the effect lasts. The host's game also casts the ones that do no damage
//      (frozen, paralysed, slowed, weakened) on its own actor for real, because the host's
//      game decides what every enemy does; ones that do damage are for show there, since
//      that damage arrives as the shooter's health word already.
//
// Log lines start "combat fx:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace RE {
class Actor;
}

namespace wp::plugin::combat_fx {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session

// For anim_events.cpp, any thread: our own character's 'staggerStart' is ours to send (true:
// it is not sent as a bare animation event), and it just happened.
bool takesStagger();
void ownStaggerEvent();
// For shots.cpp, any thread: a shot of our own character landed. Form ids; `collidee` is
// the reference it hit (0 = the world), `point` where.
void ownImpact(std::uint32_t projectile, std::uint32_t weapon, std::uint32_t explosion, std::uint32_t collidee, const float point[3]);
// For shots.cpp, any thread: the explosion of a shot our game fires for a stand-in is taken off.
bool defuseStandInBlasts();
// For gore.cpp, game thread: our own game saw a body part come off this actor.
void ownLimbOff(std::uint32_t hostRef, std::uint32_t ourRef);
// For npcs.cpp, game thread: an actor only our game has that must not be hidden (our own
// Mysterious Stranger).
bool keepLocal(RE::Actor* actor);

// Session thread, every tick of a session: what happened in our game since the last call.
std::vector<CombatFx> take();
// Game thread: what happened in another player's game. `name` is that player's name.
void apply(const CombatFx& fx, const std::string& name);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::combat_fx
