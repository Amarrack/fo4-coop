#pragma once
// Magazines and bobbleheads belong to the whole party (Nick, Dec 20: "if anyone picks it
// up it gives it to everyone in the whole game ... if anyone new joins they just get the
// same magazine buffs as I do. Same for bobbleheads").
//
//  - Our own character getting a magazine (a book that teaches a perk, an actor value or a
//    spell) or one of the 20 bobbleheads of Fallout4.esm, from the ground or out of a
//    container, is reported to the host.
//  - The host keeps the party's list for the session and tells every player. At the start
//    of a session the host's own save counts too: the magazines whose perk the host's
//    character has (or that it carries) and the bobbleheads it carries.
//  - A player who hears of one gets it in their own game: the item is added to their
//    character ("player.additem"), which is what the game reacts to when a player picks
//    one up. A few seconds later we look whether it took: a magazine's perk is added
//    directly if it is still missing, and a SPECIAL bobblehead or "You're SPECIAL!" whose
//    stat did not rise gets its +1 (collectible_fallback). What a skill bobblehead does is
//    not known to us; the log says whether anything happened.
//  - Each record counts once: a player who already has the magazine's perk or carries
//    that bobblehead gets nothing twice. The world's copy someone picked up travels with
//    the record (Collected.ref) and every other game switches its own copy off, so nobody
//    can collect the same one again (Dec 21 test: the loose-object watch missed the
//    museum's Perception bobblehead on the host, the guest picked up its own copy and had
//    two, and its Perception went up twice). A container's copy is containers.h's.
//  - Should a player still pick up a world copy of a record the party already has (it was
//    not switched off in time), the extra one is taken back out of their inventory and a
//    SPECIAL stat it raised a second time is put back (collectible_fallback).
//
// Not covered: bobbleheads the host has put on a display stand (they are not carried, so
// the start-of-session look doesn't see them); a guest's collection from before the
// session (only the host's save counts). INI share_collectibles, collectible_fallback.
// Log lines start "collectibles:".
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::collectibles {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)

struct Found {
    std::uint32_t item = 0;
    bool          before = false;    // our save had it before the session (host's look at the start)
    std::uint32_t ref = 0;           // the world's copy it was picked up from, 0 = none
};
// Session thread, every tick of a session: what our own character collected since the
// last call.
std::vector<Found> take();
// Game thread, host, once per session: what our own save already has.
void reportOwn();
// Game thread: another player collected it (`who`: their name, empty = before we joined
// or before the session).
void apply(const Collected& c, const std::string& who);
// Game thread, every frame: looks whether what we were given took.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::collectibles
