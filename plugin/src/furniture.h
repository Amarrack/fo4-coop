#pragma once
// Furniture: crafting stations (weapons, armor, chems, cooking, power armor), chairs,
// benches and beds.
//
// Nick (Dec 20): "Animations also don't line up on the cooking station ... Also we can
// both use it at the same time." Before this, a stand-in only copied its player's
// position and movement values, so a player working at a station showed up as a stand-in
// standing (or walking on the spot) somewhere around it, and nothing kept the other
// player from using the same station.
//
// What happens now:
//  - Our own character: the game announces when an actor goes into or out of a piece of
//    furniture (TESFurnitureEvent). Ours is noted and goes out with every snapshot
//    (ActorState::furniture and ::furnitureBase), so the others always know.
//  - Another player's stand-in: when its player uses furniture, the stand-in is put into
//    our own copy of that furniture (Actor.SnapIntoInteraction), so the game plays its
//    furniture animation at the furniture's own spot, the same as on its player's PC.
//    Our copy is the reference with the same id and record; one built in a settlement has
//    another id on every PC, so then the nearest one of the same record is taken. While it
//    is in, nothing moves or animates it. When its player gets up, it is moved onto itself
//    (ObjectReference.MoveTo), the one call known to get an NPC out of furniture, and its
//    movement is copied again.
//  - One player at a time: while another player uses a piece of furniture, our copy of it
//    can't be used (ObjectReference.BlockActivation) and trying says who is on it. The
//    block is lifted when they get up, leave, or the session ends. A save made meanwhile
//    would keep the block, so the blocked ids are also written to
//    Data/F4SE/Plugins/WastelandParty-locks.txt and lifted after the next load.
//
// Not covered: power armor (it is furniture to the game, but getting in and out of a suit
// is its own work), seats on an actor (the Vertibird), and the host's NPCs at furniture.
// INI sync_furniture, furniture_lock. Log lines start "furniture:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/types.h"

namespace RE {
class Actor;
class TESObjectREFR;
}  // namespace RE

namespace wp::plugin::furniture {

void configure(const Settings& s);
void install();     // once the game's data is loaded: the event sinks
void afterLoad();   // a save was loaded: lift blocks it kept from an earlier session
void frame();       // game thread, every frame

bool syncOn();      // any thread: stand-ins are put into their player's furniture
bool lockOn();      // any thread: furniture someone else uses is blocked here

// What our own character is using now: the reference's id and its record; 0 = none.
// Game thread (it also notices a missed "got up").
struct Seat {
    std::uint32_t ref = 0;
    std::uint32_t base = 0;
};
Seat own();

// Game thread. Our own copy of another player's furniture: the same reference when it is
// loaded here and is placed from the same record, otherwise the nearest loaded furniture
// of that record within a few meters of `near`. Null when there is none.
RE::TESObjectREFR* findOurs(std::uint32_t ref, std::uint32_t base, const Vec3& near);

// Game thread, from the stand-ins, once per update: which of our references each other
// player is using right now (only those using one). Blocks and unblocks to match.
struct User {
    NetId         avatar = kInvalidNetId;
    std::uint32_t ref = 0;    // our own reference
    std::string   name;       // their character's name, for "X is using this"
};
void setUsers(const std::vector<User>& users);
// Session over: every block of ours is lifted.
void clear();

std::vector<std::string> debugLines();  // any thread

}  // namespace wp::plugin::furniture
