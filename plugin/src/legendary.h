#pragma once
// Legendary enemies: which enemy is legendary, when it mutates and what it drops are the
// host's word.
//
// How the game does it (read from Fallout4.esm and its scripts):
//  - A legendary enemy is an actor made from one of the "...Legendary" NPC records, which
//    carry the keyword EncTypeLegendary (001CF26C). Which enemy of a group gets such a record
//    is rolled when the game fills in a leveled spot, by each game on its own: the host's
//    raider can be legendary where the guest's own copy of the same reference is not.
//  - The record carries an ability (AbLegendary...) whose script AbLegendaryScript waits for
//    a hit in its own game: under half health, once (its PoweredUp flag), it casts a
//    power-up spell on itself (full health, a buff), plays a sound and shows "... has
//    mutated!".
//  - The legendary item is put into the actor by a race ability's script when the actor
//    loads; it lies in the body like anything else it carries.
//
// What this module and npcs.cpp do with that:
//  - Which one: the host already names the record each of its actors is made from. A guest
//    whose own copy of the same reference is of another kind (legendary there, plain here, or
//    the other way round) switches its own copy off for the session and shows a copy placed
//    from the host's record instead (INI legendary_swap; npcs.cpp).
//  - Mutation: only the host's enemy mutates. On a guest the script's PoweredUp flag is set
//    as soon as a legendary copy shows up, so its own script never fires (INI legendary_hold);
//    when the host's mutates, the guest is told (Mutation), shows the message and casts the
//    same power-up on its copy, for the glow. Health is the host's anyway.
//    The host's script only hears hits in the host's own game, and a guest's hit arrives as
//    plain damage. So when a guest's hit takes a legendary under half health, the host does
//    what the script would have: sets the flag, casts the power-up, tells everyone.
//  - The drop: a body's contents are the host's (containers.h), the legendary item with its
//    parts included, so every player finds the host's item, once.
//
// INI sync_legendary, legendary_swap, legendary_hold. Log lines start "legendary:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::legendary {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session
// Whether NPC record `npcForm` (or one it is built from) is a legendary one. Game thread.
bool isLegendaryRecord(std::uint32_t npcForm);
bool isLegendary(RE::Actor* actor);
// Guest, game thread: should our own actor (made from record `ours`) make way for a copy
// placed from the host's record `hosts`? True when exactly one of the two is legendary.
bool shouldSwap(std::uint32_t ours, std::uint32_t hosts);
// Host, game thread: a guest's hit just took health off our actor `ref`.
void guestHit(std::uint32_t ref);
// Host, session thread, every tick: the legendary enemies of ours that mutated since the last call.
std::vector<Mutation> take();
// Guest, game thread: the host's legendary enemy mutated (or had before we joined).
void apply(const Mutation& m);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::legendary
