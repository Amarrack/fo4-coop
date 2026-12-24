#pragma once
// Enemies scale with the number of players near a fight (design: "Enemy scaling with
// party size"; the numbers and the counting are in core wp/scaling.h).
//
// The host's INI decides (enemy_scaling: 0 off, 1 normal, 2 hard) and its rules go to
// every guest (PartyScaling). Nothing is changed on any enemy:
//  - More enemy health: when one of the party hurts anyone outside it, the game that
//    works out that hit gives part of the loss straight back, before the game reacts to
//    it (the health-damage hook of party_hits.cpp). With two players near, 160 damage
//    leaves 100 off. Each game does it for its own player's hits, so a guest's copy does
//    not die of a hit the host's enemy survives, and what the guest reports to the host
//    is already the scaled loss. On the host, another player's grenade (which the host's
//    game works out) is scaled the same way.
//  - More enemy damage: on the host, a hit by anyone outside the party on the host's
//    character or on a stand-in takes a little more off. A stand-in's loss is what its
//    player is sent, so guests get the scaled damage with nothing to do themselves.
//  - More legendary enemies: on the host (whose game rolls every enemy) the game's own
//    fDiffMultLegendaryChance_* settings are multiplied while players are near, and put
//    back when the session ends.
//
// Unproven in game: all of it. The log says what it does ("scaling:").
#include <cstdint>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::scaling {

// The INI as loaded (our rules if we host).
void configure(const Settings& s);
// What a host with our INI tells its guests.
PartyScaling hostRules();
// Any thread. The rules of the session we are in now (our own if we host).
void sessionRules(const PartyScaling& rules, bool weHost);
// Any thread. No session: nothing is scaled, the game's legendary chance is put back.
void sessionEnded();
// Every frame, game thread: where the party stands, the legendary chance, the log.
void onFrame();

// For the health-damage hook, any thread. The share of a party member's hit on someone at
// this place that stays off (1 = all of it, nothing is scaled).
float keptShareAt(float x, float y, float z);
// How many times its damage an enemy's hit on a party member at this place does (1 = as
// the game worked it out). Only ever above 1 on the host.
float damageFactorAt(float x, float y, float z);
// The hook did it: counted for the log.
void noteHealthScaled(float given);
void noteDamageScaled(float added);

}  // namespace wp::plugin::scaling
