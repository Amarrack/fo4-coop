#pragma once
// Loose objects moved by physics: an item lying around that gets kicked, shot, blown away
// or thrown, an item someone drops, a movable static.
//
// The rule: whoever's game is moving an object says where it is, everyone else puts their
// own copy there.
//  - Each PC watches the loose objects around its character. One that moves by that PC's
//    own physics is reported many times a second while it moves, and once more, reliably,
//    where it comes to rest.
//  - A PC that receives a report glides its own copy of that object to the reported place
//    (the game's TranslateTo) and sets it exactly at rest. While reports for an object
//    arrive, its own movement here is not reported back. If the host and a guest both
//    move the same object, the host's reports win.
//  - "Its own copy" is the reference with the same id and record (same save, same load
//    order). An item someone dropped while playing has an id of its own on that PC, so
//    the others place a new one from the same record. When the owner's item is gone
//    (picked up), the copies go; when someone picks up their copy, the owner's goes.
//
//  - The host's world is the one everyone sees (object_host_world): the host tells once
//    where every loose object around it lies, and a guest puts its own copy there when it
//    lies elsewhere. A guest's own dropped items from before the session are hidden while
//    it is in the session, unless the host's game has the same item (the same save).
//  - An item of the world itself that someone takes is switched off for everyone
//    (object_pickups).
//
//  - A body someone carries (grab key on a dead actor) is reported like a carried item:
//    where its centre bone is, while carried and until it settles, then where it came to
//    rest; the others move their body of the same actor there (body_carry, body_move):
//    steered after the carrier's every frame through its physics, so it doesn't stutter.
//
// Not covered here: bodies that only fall (npcs.h moves a guest's body to where the host's
// came to lie), thrown grenades and mines (throwables.h), and what the host took
// from the world before the session (the guest still has it until the host's save is
// handed over on joining).
//
// Game thread unless it says otherwise.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::objects {

void configure(const Settings& s);  // any thread
bool enabled();                     // any thread
int  every();                       // any thread: ticks between two looks

// What our own game moved since the last call. `we`: our player id.
struct Report {
    std::vector<ObjectState> moves;  // still moving
    std::vector<ObjectState> rest;   // came to rest
    std::vector<ObjectGone>  gone;   // ours that are gone, or a copy of someone's we picked up
};
Report sample(PlayerId we);

// What another player's game moved.
void apply(const std::vector<ObjectState>& objects, bool rest, PlayerId we);
void gone(const ObjectGone& g, PlayerId we);
// Someone joined (or a guest is past a loading screen): what the others were told once
// (where the loose objects around the host lie, the items we dropped) is told again.
void playerJoined(const char* why = "a player joined");
// A body (our reference id) that someone carries, or carried in the last seconds: npcs.h
// leaves it to them. Game thread.
bool bodyInUse(std::uint32_t ours);
// Host, game thread: one of its actors (our reference id) died just now; how its body falls
// and where it comes to lie is told to the others from now until it lies still.
void bodyFell(std::uint32_t id);
// Every frame, game thread: a body another player carries is steered after it, so it moves
// smoothly between two of their reports.
void onFrame();
// Session over: nothing is driven anymore.
void clear();

// The containers of the world (boxes, safes, lockers, workbenches) that are loaded within
// `meters` of our own character or of another player's stand-in. Game thread. Works with
// object sync switched off too. (For containers.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyContainers(float meters);
// Game thread. Living actors (not players or stand-ins) loaded within `meters` of any
// player, also those the game created while playing. (For vendors.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyLiving(float meters);
// Game thread. Dead actors (not players or stand-ins) within `meters` of any player, also
// those the game created while playing: what their bodies hold is looted like a container.
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyBodies(float meters);
// Game thread. Every actor but the players' own characters and their stand-ins, alive or
// dead, loaded within `meters` of our own character; those the game created while playing
// too. (For gore.h and legendary.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyActors(float meters);
// Game thread. The references the game created while playing (FF ids) that are instances of
// record `baseForm`, loaded within `meters` of our own character. (For fx.h: the lights we
// place for stand-ins, to find one a save kept.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyMadeOf(std::uint32_t baseForm, float meters);
// The references of the world that carry a lock (doors, gates, safes, containers,
// terminals; locked or not) loaded within `meters` of our own character. Game thread.
// (For locks.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyLocks(float meters);
// The things of the world that break in stages (explosive barrels, cars, gas pumps, fusion
// boxes...) loaded within `meters` of our own character. Game thread. (For destruction.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyBreakables(float meters);
// What burns, leaks or glows (fire left by a molotov, a gas cloud, a radiation puddle) in
// the cells our own character and the stand-ins are in, within `meters` of our character:
// those the world was built with and those made while playing. Game thread. (For hazards.h.)
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyHazards(float meters);
// For switches.h: what is loaded within `meters` of our own character, in its cell and the
// cells other players and moving actors are in. `what` picks (kWatch... added up):
//  - mines lying in the world (placed by the game's files; enabled, with 3D),
//  - fixtures a terminal or a script switches on and off (activators, statics, movable
//    statics, lights, doors, terminals of the game's files), switched off ones too,
//  - living actors that are not players (those the game created while playing too).
inline constexpr unsigned kWatchMines = 1, kWatchFixtures = 2, kWatchActors = 4;
struct Watched {
    RE::NiPointer<RE::TESObjectREFR> ref;
    unsigned                         what = 0;       // one of kWatch...
    bool                             disabled = false;
};
std::vector<Watched> nearbyWatched(float meters, unsigned what);
// For the drift check (drift_check.h), all loaded within `meters` of our own character and
// with ids from the game's files: the doors and the containers with a lid; the items lying
// in the world that can be picked up; the actors, alive or dead (not players' stand-ins).
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyDoors(float meters);
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyWorldItems(float meters);
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyActorsToCheck(float meters);  // (nearbyActors above is gore.h's, with other limits)
// An item of the world itself in our own game: 1 lying there, 0 gone (taken, switched
// off), -1 our game can't tell (its place isn't loaded here).
int itemHere(std::uint32_t ref);
// Settlement building (workshop.h). The references the game created while playing (FF ids)
// that are not actors, loaded within `meters` of our own character or of another player's
// stand-in: what was built is among them. Game thread.
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyMade(float meters);
// The references of the world itself (ids from the game's files) around our own character
// that our game holds as deleted, of the kinds that stand in a settlement (statics,
// furniture, trees, lights, doors, containers...): what was scrapped is among them.
std::vector<RE::NiPointer<RE::TESObjectREFR>> nearbyDeleted(float meters);
// The loaded, enabled reference of record `baseForm` nearest to `at`, within `meters`, in
// our own character's cell and the cells next to it; ids made while playing (FF...) count
// too. Null when there is none. Game thread. (For furniture.h: a station built in a
// settlement has another id on every PC.)
RE::NiPointer<RE::TESObjectREFR> nearestOf(std::uint32_t baseForm, const RE::NiPoint3& at, float meters);

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::objects
