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
// Every box the host's game runs (its own character's walk-ins and the guests') is then
// run in every guest's game too, as if that guest had walked in: a radroach waiting under
// the ground is the same actor on every PC (same id), and in a guest's game it stays
// buried, invisible and unkillable until its own game wakes it (sixth Steam test, Dec 20).
// Waking it there doesn't double anything; what such a box creates new in a guest's game
// is hidden there (npc_suppress_local), the host's copy is shown instead.
//
// The game hands each trigger event to its script system through one object
// (GameScript::BasicEventHandler), which is hooked here: the vtable of its trigger-enter
// and trigger-leave parts, found by asking the game's own type information.
// INI trigger_sync.
//
// Random encounters (INI encounter_sync, encounter_scripts): a box of this kind doesn't
// hold anything; its script asks the game's story manager for an encounter, and the story
// manager picks one of many at random (a trader such as Gene with his dogs, super mutants
// against stingwings, a camp). A guest's game running the box rolled another one than the
// host's (Nick's test, Dec 22: Gene on the road for the friend only). So a guest's game
// never runs such a box: not for its own walk-in (always sent to the host, also when
// nobody is near), not when the host's game ran it, and not when the area loads (the
// box's script is not told) until the host's game has rolled one from that box. Then the
// guest's game runs that very encounter (encounters.h): the box is released, its script is
// told what it missed, and the story manager lets only the host's quest start.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"

namespace wp::plugin::triggers {

struct Entered {
    std::uint32_t trigger = 0;
    std::uint8_t  slot = 1;
};

// Host: a trigger box our game ran; every guest's game runs it too. `who`: the player who
// walked in (0 = the host).
struct Ran {
    std::uint32_t trigger = 0;
    std::uint8_t  slot = 1;
    int           who = 0;
};

void configure(const Settings& s);  // any thread
void install();                     // once, when the game's data is ready (game thread)
// Session thread, every tick: whether we are a guest in a session right now, or the
// host of one with somebody in it.
void setRole(bool guest, bool host);
// Session thread (host): trigger boxes our game ran, for every guest.
std::vector<Ran> takeRan();
// Game thread, guest: the host's game ran a trigger box; ours runs it too, with our own
// character, so the creatures waiting in it (buried radroaches, molerats) wake up here
// as well. They are the host's actors under the same ids, and follow the host's.
void runForHost(std::uint32_t trigger, std::uint8_t slot, int who);
// Game thread, guest: a creature at `where` may be on its way out of hiding after one of
// the host's boxes ran here moments ago; our own game's animation for it is let through.
bool waking(const RE::NiPoint3& where);
// Session thread: trigger boxes our character walked into, for the host.
std::vector<Entered> take();
// Game thread, host: a guest walked into a trigger box: our game runs it.
void runForGuest(std::uint32_t trigger, std::uint8_t slot, int player);
// Whether random encounters are the host's alone (encounter_sync with trigger_sync). Any thread.
bool encountersHostOnly();
// Whether the reference is a random-encounter box (one of encounter_scripts on it). Any thread.
bool isEncounterBox(RE::TESObjectREFR* ref);
// Game thread, guest: the host's encounter from this box is to run in our game too. From
// now on the box's script hears everything in our game, and is told at once what it missed
// so far (the area loaded, we walked in); `force`: told all of it whether missed or not.
// False (and why in `said`) when the box isn't there in our game.
bool releaseEncounterBox(std::uint32_t trigger, bool force, std::string& said);
// Game thread, guest: the host's encounter from this box is over: its script is not told again.
void holdEncounterBox(std::uint32_t trigger);
// Whether we are a guest in a session right now. Any thread.
bool guestNow();
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab (any thread).
std::vector<std::string> debugLines();

}  // namespace wp::plugin::triggers
