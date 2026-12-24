#pragma once
// NPCs and creatures of the host's world ("host-owned NPC sync", design doc Phase 1).
//
// The rule from the design: every actor has one owner, the owner simulates it, everyone
// else plays it back. The host owns the world's actors. So:
//
//  - The host reads the actors its game is really simulating around it (every actor
//    whose animation runs, see anim_drive::liveActors) a few times a second: position,
//    heading, speed, the animation values its graph is fed, weapon out, sneaking, health,
//    dead. Each goes out as a snapshot, and every animation event the host's game sends
//    it (move start, attack, draw ...) goes out as an event.
//  - A guest finds its own copy of the same actor (same reference id: same load order,
//    same save), puts it exactly where the host has it every frame, feeds its animation
//    the host's values, replays the host's events on it, and refuses the events its own
//    game sends it, so its own AI can't act the body.
//
// Actors that exist in the save under the same id on both PCs are matched by that id.
// Actors the host's game creates while playing (ids FFxxxxxx) differ per PC: the host
// sends the record each was made from, a guest places a copy from it, and hides the
// actors only its own game created. Health and deaths follow the host; a guest's own
// hits are sent to the host and applied there. Who enemies attack is aggro.h.
//
// All functions are for the game thread unless they say otherwise.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::npcs {

struct Sample {
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;
    ActorState    state;   // id is filled in by the session
    // What it wears and holds, when that changed or is due again (NpcGear); else empty.
    std::optional<std::vector<EquippedItem>> gear;
};

struct View {
    NetId         id = kInvalidNetId;
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;
    ActorState    state;
    // The newest word the host sent about it, not the smoothed one shown a moment in the
    // past: dead or alive and its health are acted on at once.
    bool          haveNewest = false;
    std::uint8_t  newestFlags = 0;
    float         newestHealth = 1.f;
};

void configure(const Settings& s);
bool enabled();   // any thread
int  every();     // any thread: ticks between two reads on the host

// Host: the actors to send this time, nearest first, at most npc_max.
std::vector<Sample> sampleHost(Tick tick);
// Host: nothing is being sent anymore (session over).
void stopHost();

// Guest: what the host says about its actors right now. Actors missing from `views`
// are given back to our own game.
void apply(const std::vector<View>& views);
// Guest, every rendered frame: exact placement between two network samples.
void frame();
// Guest: what the host's actor `id` wears and holds; our copy is dressed the same.
void applyGear(NetId id, const std::vector<EquippedItem>& items);
// Guest: an animation event the host's game sent this actor.
void playEvent(NetId id, const std::string& name);
// Guest, game thread: our reference `ourRef` is the host's `hostRef` (the same role of a
// random encounter both games run, encounters.h). An actor of ours shows the host's actor
// from now on, in place of a placed copy; for anything else only the ids are matched (what
// hostIdOf/ourIdOf answer). True when this was news.
bool pair(std::uint32_t hostRef, std::uint32_t ourRef);
// Guest, any thread: our game runs the NPCs of its area for the players around us (we are
// the area's steward, wp/stewards.h): sampleHost() reads them for the others, and what only
// our own game created is no longer hidden. False again: back to a plain guest.
void setSteward(bool steward);
// Guest, game thread: is this reference of ours showing another game's actor right now?
bool mirrored(std::uint32_t ourRef);
// Game thread (fates.h): our own living, loaded actor `ref` died in another game where ours
// was not looking, and dies here now, in nobody's name. `attempt` counts from 1; odd tries
// empty its health and call the script kill, even ones the game's own kill. False when
// nothing could be tried.
bool fateKill(std::uint32_t ref, int attempt);
// Guest, game thread: a death we were chasing is off (the actor lives again in the host's game).
void forgetDeath(std::uint32_t ourRef);
// Guest: gives every actor back to our own game (session over).
void clear();
// Guest, game thread: the session is ours to host now. Every actor that showed the old
// host's goes back to our own game, and the copies we placed for actors only the old host's
// game had stay: from here on they are ours to run and to send.
void takeOver();
// A game was just loaded (any thread): a save made during a session keeps the copies we
// placed and the actors we hid; they are undone a few seconds from now (INI npc_cleanup).
void afterLoad();

// Damage. The host's game owns every actor's health. A guest shows the host's health on
// its copies; when one of them loses health in the guest's own game while the guest's
// player is attacking, that loss is the guest's hit: it is queued here (as a fraction of
// the actor's full health, since a leveled actor can have different numbers per PC), sent
// to the host, and applied there. Deaths come back from the host like any other state.
struct Hit {
    NetId target = kInvalidNetId;
    float fraction = 0.f;
};
std::vector<Hit> takeHits();  // any thread
// Host: a guest's hit on one of our actors.
void applyHit(std::uint32_t refForm, float fraction, NetId attacker);
// A guest: the host's world hit our character's stand-in there for `points` of health
// (see Puppets::measureDamage); our own character takes it (INI player_damage).
void hurtPlayer(float points);

// Actor ids between games, for bodies someone carries (objects.h). An actor of the save
// has the same id everywhere; one the host's game created while playing is a copy with an
// id of its own on a guest. 0 = no such actor known. Game thread.
std::uint32_t hostIdOf(std::uint32_t ours, bool weHost);
std::uint32_t ourIdOf(std::uint32_t hosts, bool weHost);
// Host, game thread: our companions among the actors the guests are told about (their
// reference ids). For settlements.h (affinity).
std::vector<std::uint32_t> hostCompanions();

// Guest, game thread: this reference of ours is one of the host's companions that nobody
// here may talk to for the whole session (its activation is blocked by us).
bool companionBlocked(std::uint32_t ref);
// For the drift check (drift_check.h), game thread. An actor of the world in our own game:
// 1 alive, 0 dead, -1 our game can't tell (no such actor; or, with `mustBeLoaded`, alive
// but not loaded here, where its life is not being played).
int lifeHere(std::uint32_t ref, bool mustBeLoaded);
// Guest: the host's game has this actor dead (or alive) and ours has stood the other way for
// a while: ours is killed like any actor the host reports dead, or brought back to life.
// False when nothing could be done (not loaded here, already so, switched off by INI).
bool hostSaysLife(std::uint32_t ref, bool alive);
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::npcs
