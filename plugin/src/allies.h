#pragma once
// Allies: the creatures and people that fight on the party's side, and who can die.
// Four things that each game used to decide for itself:
//
//  - Calmed and commanded creatures (sync_allies). Wasteland Whisperer, Animal Friend and
//    Intimidation calm an enemy with a spell the player's character casts on it; inciting it
//    is another. The host's game runs every enemy, so a guest's calm on its own copy changed
//    nothing: the enemy kept attacking. Now each game watches the effects its own character
//    put on the actors around it; a calming, frightening, inciting or commanding one is told,
//    and every other game puts the same spell on its own actor, cast by that player's
//    stand-in. One that ends early (the creature was attacked) is taken off there too.
//    Robots switched off or blown up through Robotics Expert are switches.h's (ActorOff,
//    ActorKilled); an incited robot is an effect like any other.
//  - Companions (companion_share). The host's companion is the host's: guests can't talk to
//    it (npcs.h). A guest standing next to it can ask for two things with a key each:
//    "follow me" (companion_follow_key, K; again to send it back) and "show me what you
//    carry" (companion_trade_key, L). The host's game tells the companion to wait and walks
//    it after that guest's stand-in; for the inventory the host says what the companion
//    carries, the guest's copy is made to carry the same and opened, and what is moved in or
//    out is done to the host's companion by containers.h, as with any container.
//  - Who can't die (sync_essential). Essential and protected actors are so in the host's
//    game by its quests; a guest's game may have them mortal (or the other way round). The
//    host tells how each stands, and a guest's copy is made the same for the session.
//  - Called-in help (sync_calls). A flare gun, an artillery smoke grenade or a synth relay
//    grenade brings fighters that the host's game has to run: only the host's game sets the
//    signal off (a guest's own loses its explosion; the host sets it off at the same spot).
//    A vertibird signal grenade brings a vertibird to ride: only the caller's own game sets
//    it off, so the caller can board it; a guest's own vertibird and crew are not hidden.
//    The throw itself travels with throwables.h.
//
// INI sync_allies, ally_effect_kinds, ally_effect_spells, companion_share,
// companion_follow_key, companion_trade_key, sync_essential, sync_calls, call_guns,
// call_throws_host, call_throws_own. Log lines start "allies:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::allies {

void configure(const Settings& s);            // any thread
void install();                               // once, when the game's data is ready (game thread)
void setRole(bool weHost, PlayerId me);       // any thread, every tick of a session
// Session thread, every tick of a session: what there is to tell.
std::vector<AllyEvent> take();
// Game thread: another game's word (on the host also a guest's wish).
void apply(const AllyEvent& e);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

// Called-in help. Any thread (the projectile hooks ask).
// Is this weapon a signal: a gun whose shot calls help, or a grenade that does?
bool isCall(std::uint32_t weapon);
// A gun (the flare gun): its shot is followed like a throw, and no copy of it is shown.
bool isCallGun(std::uint32_t weapon);
// Does the host's game set this signal off (true) or the caller's own (false)?
bool hostRuns(std::uint32_t weapon);
// Should our own signal lose its explosion (we are a guest and the host's game sets it off)?
bool defuseOwn(std::uint32_t weapon);
// Should another player's signal go off in our game (only on the host, for the host's kind)?
bool setOffHere(std::uint32_t weapon);
// Our own signal went off (game thread): what our game creates in the next minutes is ours.
void ownCallWentOff(std::uint32_t weapon);
// Guest, game thread: is what our own game creates right now help we called ourselves (a
// vertibird and its crew)? Then it is not hidden (npcs.h).
bool keepOwnSpawns();

// Game thread: can this actor only go down, not die (its own flag or its record's)?
bool cantDie(RE::Actor* actor);

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::allies
