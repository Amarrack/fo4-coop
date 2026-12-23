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
// Power armor (Dec 21: "Animation for getting in and out of power armor is not synced ...
// it left the power armor up there so he was able to get in his own power armor as
// well"). A suit is furniture to the game too, but it is worn, not sat in, so it has its
// own path, sync_power_armor:
//  - Our own character: getting into a suit (the furniture event for a frame with the
//    FurnitureTypePowerArmor keyword) and wearing it (the game's own "actor in power
//    armor" test, with the frame from PlayerCharacter::lastUsedPowerArmor) go out in the
//    same ActorState::furniture fields, with ActorFlags::kPowerArmor set.
//  - Another player's stand-in climbs into our copy of the same frame: the frame's own
//    activation by the stand-in first (the game's enter animation), and if it isn't in
//    after a few seconds, Actor.SwitchToPowerArmor(frame) (at once). So the frame is gone
//    from where it stood on every PC, and the stand-in wears the same suit, pieces, paint
//    and all, from our copy of that frame. When its player gets out,
//    Actor.SwitchToPowerArmor(None) puts it out and the frame stands where it got out.
//  - One player per suit: while another player is in a suit (or getting in), our copy of
//    the frame is blocked like furniture ("<name> is using this").
//  - The armor pieces and the fusion core going from the frame into the wearer's
//    inventory (and back on the way out) are the suit going on, not looting: containers
//    don't share them (suitTransfer), and a stand-in's gear leaves power armor pieces to
//    its frame.
// Not covered: seats on an actor (the Vertibird). The host's NPCs at furniture: npcs.h.
// INI sync_furniture, furniture_lock, sync_power_armor, power_armor_animated.
// Log lines start "furniture:" and "power armor:".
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

bool powerArmorOn();       // any thread: suits are shared (sync_power_armor)
bool powerArmorAnimated();  // any thread: a stand-in climbs in the game's way first

// A power armor frame (furniture with the FurnitureTypePowerArmor keyword).
bool isPowerArmor(const RE::TESObjectREFR* ref);

// Furniture an actor sits, lies, leans or works in: a furniture record's reference that is
// neither a power armor frame nor a seat on an actor.
bool isSeat(RE::TESObjectREFR* ref);

// What our own character is using now: the reference's id and its record; 0 = none.
// Game thread (it also notices a missed "got up").
struct Seat {
    std::uint32_t ref = 0;
    std::uint32_t base = 0;
};
Seat own();

// Our own character's power armor: the frame it is getting into or wearing; 0 = none.
// Game thread, once per snapshot (it also notices getting out).
Seat ownSuit();
std::uint32_t ownSuitId();  // any thread: what ownSuit() last said (0 = none)

// Any thread: items moving between our own character and this container are the suit
// going on or coming off (it is the frame we are in, getting into, or just got out of).
bool suitTransfer(std::uint32_t container);

// Any thread: the game's own "this actor is in power armor" (false where the Address
// Library doesn't know it).
bool inPowerArmor(const RE::Actor* actor);

// Game thread. Our own copy of another player's furniture: the same reference when it is
// loaded here and is placed from the same record, otherwise the nearest loaded furniture
// of that record within a few meters of `near`. Null when there is none.
RE::TESObjectREFR* findOurs(std::uint32_t ref, std::uint32_t base, const Vec3& near);

// Game thread. Our own copy of another player's power armor frame: the same reference
// (also while a stand-in wears it and it is out of the world), otherwise the nearest frame
// of that record within a few meters of `near`. Null when there is none.
RE::TESObjectREFR* findSuit(std::uint32_t ref, std::uint32_t base, const Vec3& near);

// Game thread, from the stand-ins, once per update: which of our references each other
// player is using right now (only those using one). Blocks and unblocks to match.
struct User {
    NetId         avatar = kInvalidNetId;
    std::uint32_t ref = 0;    // our own reference
    std::string   name;       // their character's name, for "X is using this"
};
void setUsers(const std::vector<User>& users);
// Game thread (talks.h): NPCs of ours another player is talking to right now, with that
// player's name. Each is blocked like furniture someone is on ("X is talking to them")
// from the next setUsers on, and freed when it is no longer in the list.
void setTalkers(const std::vector<User>& talkers);

// Game thread. A frame of ours switched off (hidden = true) while its player wears the
// suit and its stand-in here would not get into it, so that no empty suit stands where
// there is none; switched on again when its player gets out. Remembered with the blocks,
// so a save made in between gets its frame back after the next load.
void hideSuit(std::uint32_t ref, bool hidden);
bool suitHidden(std::uint32_t ref);
// Session over: every block of ours is lifted.
void clear();

std::vector<std::string> debugLines();  // any thread

}  // namespace wp::plugin::furniture
