#pragma once
// Trigger boxes: the invisible boxes of the world that start something when the player
// walks in. An ambush (radroaches crawling out of the ground in Sanctuary, ghouls
// getting up, raiders jumping out), a burrowing creature waking up, an encounter spawned
// by script, a quest moving on.
//
// Every game runs its own world, so without this each player who walks in starts the
// encounter in their own game only: the other player sees nothing, and two players walking
// in start it twice (Nick's test, Dec 20: radroaches in Sanctuary seen by one player only).
//
// The host's world is the one that counts. So on a guest, our own character walking into
// a trigger box is NOT given to the guest's own scripts: it is sent to the host, and the
// host's game gets it as if the host's own character had walked in. The encounter starts
// once, in the host's world, and its creatures reach every guest like the rest of the
// host's actors (npcs.h: the host sends what is around every player, and a guest shows an
// actor its own game still has switched off when the host's has it out).
//
// Where no other player is anywhere near (a guest who ran off on their own), the guest's
// own game runs it as before: the host's game hasn't loaded that place.
//
// The game hands each trigger event to its script system through one object
// (GameScript::BasicEventHandler), which is hooked here: the vtable of its trigger-enter
// and trigger-leave parts, found by asking the game's own type information.
// INI trigger_sync.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"

namespace wp::plugin::triggers {

struct Entered {
    std::uint32_t trigger = 0;
    std::uint8_t  slot = 1;
};

void configure(const Settings& s);  // any thread
void install();                     // once, when the game's data is ready (game thread)
// Session thread, every tick: whether we are a guest in a session right now.
void setGuest(bool guest);
// Session thread: trigger boxes our character walked into, for the host.
std::vector<Entered> take();
// Game thread, host: a guest walked into a trigger box: our game runs it.
void runForGuest(std::uint32_t trigger, std::uint8_t slot, int player);
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab (any thread).
std::vector<std::string> debugLines();

}  // namespace wp::plugin::triggers
