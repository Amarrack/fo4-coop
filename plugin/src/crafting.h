#pragma once
// Crafting: chem benches, stoves, weapon and armor benches.
//
// What is made at a station goes into the maker's own inventory, and inventories are each
// player's own, so the item itself needs no sharing; on a stand-in the weapon's and
// armor's parts are already its player's (looks.h, puppets.h), and in a container or on
// the ground they travel with the item (containers.h). What was not shared:
//  - What crafting takes. In a settlement a station takes components out of the
//    settlement's workbench, and the host's workbench is the one that counts
//    (containers.h). A guest's crafting changed only its own copy, which the host's
//    contents then put back: free components. Now a guest's crafting is told to the host
//    the same way its building is (workshop.cpp, INI workshop_materials).
//  - That anything happened. The others saw a stand-in at a station and nothing else. Now
//    every game watches its own player's inventory while a crafting menu is up: an item
//    there is more of when the menu's work is done was made, a weapon or a piece of armor
//    whose parts changed was modified. The others are told (StoryEvent Made) and see a
//    line: "Nick made 2 Stimpak", "Nick modified 10mm Pistol".
// INI sync_crafting, craft_notice. Log lines start "crafting:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::crafting {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)
// Game thread: one of the game's crafting menus is up on our screen.
bool menuOpen();
// Session thread, every tick of a session: what our own player made since the last call.
std::vector<StoryEvent> take();
// Game thread: another player made or modified something (`who`: their name).
void apply(const StoryEvent& e, const std::string& who);
void onFrame();  // game thread
void clear();    // session over (game thread)

}  // namespace wp::plugin::crafting
