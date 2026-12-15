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
// This first step covers actors that exist in the save under the same id on both PCs.
// Actors the game creates while playing (ids FFxxxxxx) differ per PC and are only
// counted: they need the host to roll every spawn (later step). Damage, death and loot
// are the next step too: a guest only logs when the host's actor is dead and its own
// copy is not.
//
// All functions are for the game thread unless they say otherwise.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/types.h"

namespace wp::plugin::npcs {

struct Sample {
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;
    ActorState    state;   // id is filled in by the session
};

struct View {
    NetId         id = kInvalidNetId;
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;
    ActorState    state;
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
// Guest: an animation event the host's game sent this actor.
void playEvent(NetId id, const std::string& name);
// Guest: gives every actor back to our own game (session over).
void clear();

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::npcs
