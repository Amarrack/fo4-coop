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
// Not covered here: bodies (npcs.h moves a guest's body to where the host's came to lie),
// thrown grenades and mines (those are projectiles of the attack), and items picked up
// from the world itself (shared loot is a later step: only dropped items are removed).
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
// Session over: nothing is driven anymore.
void clear();

// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::objects
