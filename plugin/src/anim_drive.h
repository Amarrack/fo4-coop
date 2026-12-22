#pragma once
// Our own animation replication for stand-ins. The player's animation-graph values
// (Speed, Direction, sync states...) arrive with every snapshot; this writes them into
// the stand-in's graph at the moment the game is about to update that graph, so nothing
// the engine wrote earlier in the frame (a standing AI has Speed 0) survives.
//
// How: a vtable hook on the stand-in's IAnimationGraphManagerHolder
// (PreUpdateAnimationGraphManager / PostUpdateAnimationGraphManager), installed from
// the first live stand-in's own vtable pointer. The hooks can run on job threads.
//
// Some values (Speed, Direction, TurnDelta ...) are polled from the actor by the engine
// during the update itself and would overwrite ours. Those "channels" are found on the
// stand-in's graph and their poll is hooked too: for stand-ins the polled value is
// replaced with the player's.
#include <string>
#include <utility>
#include <vector>

#include "wp/types.h"

namespace wp::plugin::anim_drive {

// One graph variable to copy. Names from the INI; "int:Name" is written as an int.
struct Var {
    RE::BSFixedString name;
    bool              isInt = false;
};
Var parseVar(const std::string& iniName);

void configure(std::vector<Var> floats, std::vector<RE::BSFixedString> bools);

// Game thread. `drive` hooks the actor's graph holder on first use and sets the values
// to write before each of its graph updates. `release` stops driving it.
void drive(RE::Actor* actor, const ActorState& s);
void release(RE::Actor* actor);
void releaseAll();

// Values we decide on this side instead of copying them from the player (the gait a
// stand-in's own animation should use). Written before each graph update like the rest.
struct Local {
    RE::BSFixedString name;
    std::int32_t      value = 0;
};
void setLocals(RE::Actor* actor, std::vector<Local> locals);

// What its player is doing, so the game's own decisions for this stand-in can be
// overruled: a stand-in is an NPC to the game, and the game puts an NPC's weapon away
// and stops its sprint when its own AI sees no reason for them (retest 10). While
// `guard` is on, the game's "put away" is refused while the player has the weapon out
// (and its "draw" while it is away), its sprint stop while the player sprints, and its
// sneak start/stop against the player's.
void configureGuard(bool on);
// True once after the game's own AI started a fight or an attack for this stand-in (both
// are refused by the guard): the caller calls the fight off. Game thread.
bool takeCombat(RE::Actor* actor);
void setWants(RE::Actor* actor, bool weaponDrawn, bool sprinting, bool sneaking);
// Only the weapon part (its player's own draw or put-away event just arrived).
void setWeaponWant(RE::Actor* actor, bool weaponDrawn);

// Left-over stand-ins (a save made during a session keeps them; nobody drives them after
// the next load). `setStandInBases` names the records stand-ins are placed from.
// `hookEarly` puts the graph hooks on before the first stand-in exists, so left-overs are
// seen outside a session too. `takeStrays` returns the form ids of actors placed from a
// stand-in record that updated their graph without being driven, since the last call;
// the caller decides which of them are really left over. `standInBaseOf` is the stand-in
// record an actor was placed from, or 0.
void setStandInBases(const std::vector<std::uint32_t>& baseIds);
bool hookEarly();
std::vector<std::uint32_t> takeStrays();
std::uint32_t standInBaseOf(RE::Actor* actor);

// ---- NPCs of the host's world -----------------------------------------------------------
// The host: `liveActors` lists the reference ids of the actors (not the player, not a
// stand-in) whose animation ran in the last `maxAgeMs`, which is every actor the game is
// really simulating around us. `setTapped` names the ones being sent to guests; every
// animation event the game sends one of them, and that its animation takes, is queued
// for `takeTapped` (reference id, event name), oldest first.
std::vector<std::uint32_t> liveActors(std::uint32_t maxAgeMs);
void setTapped(const std::vector<std::uint32_t>& refIds);
std::vector<std::pair<std::uint32_t, std::string>> takeTapped();
// A guest: `actor` is its copy of an NPC the host simulates. While `on`, every animation
// event its own game sends it is refused (walk, attack, draw: its own AI must not act
// the body), and only events replayed from the host get through. Needs `drive` first.
void setMirror(RE::Actor* actor, bool on);
// An event that makes an actor fall dead: Ragdoll, RagdollInstant, DeathAnim...
bool isDeathEvent(const char* event);
// A mirror's own game sent it a ragdoll while it still counted as alive, and it was refused:
// which one ("Ragdoll" / "RagdollInstant"), once; nullptr when none. For the copy that turns
// out to have died on that frame.
const char* takeRefusedDeath(RE::Actor* actor);

struct Stats {
    bool          hooked = false;
    std::uint64_t preUpdates = 0;   // times the game asked to update this stand-in's graph
    float         wrote = 0;        // first variable: what we wrote last
    float         readBack = 0;     // ... and what the graph held after its update
    bool          readOk = false;
    std::uint64_t channelWrites = 0;  // polled values we replaced (Speed, Direction ...)
    int           channels = -1;      // channels on its graph that go through our hook; -1 = not looked yet
    std::uint64_t blockedDraws = 0;   // the game's own draw/put-away calls we refused
    std::uint64_t blockedEvents = 0;  // the game's own animation events we refused
};
Stats stats(RE::Actor* actor);
// One line for the log: which copied values this stand-in's graph kept, changed or lacks.
std::string describe(RE::Actor* actor);

}  // namespace wp::plugin::anim_drive
