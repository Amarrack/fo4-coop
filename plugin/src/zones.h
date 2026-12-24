#pragma once
// Enemy levels and area resets: the host's game decides both.
//
// How the game does it (CommonLibF4's BGSEncounterZone, the game's ECZN records):
//  - Every dungeon, town and stretch of wasteland belongs to an encounter zone. The first
//    time its player walks in, the zone is locked at a level: the player's own, kept inside
//    the zone's minimum and maximum. Every "one of these by level" list in the zone, the
//    enemies (a Raider Scum or a Raider Veteran) and the loot in the boxes, is picked for
//    that level. Each game does this for its own player, so the host at level 30 and a
//    guest at level 8 get two different sets of enemies in the same building.
//  - The zone also keeps three clocks in game hours: when its player last left, last came
//    in, and when it is due to refill. A place the player cleared refills by them, and
//    every save has its own, so one player's Corvega can be full of raiders again while
//    the other's is still empty.
//  - A location (LCTN) carries the "cleared" mark the map shows; a cleared place takes
//    longer to refill.
//
// What this module does:
//  - The host reads all of its zones every two seconds and all of its locations every five,
//    and what changed goes to the guests (ZoneStates, PlaceStates; everything to who joins).
//  - A guest writes the host's level and clocks into its own zone records, and the host's
//    cleared marks into its own locations, and checks them again every two seconds (its own
//    game writes them too when it walks in somewhere). A zone the host has never been in is
//    given the level it would lock at for the host's character (zone_unvisited); its clocks
//    are left alone. What the guest's records held before is put back when the session ends.
//  - An enemy that is already standing there was picked earlier, perhaps for another level.
//    Where a guest's copy of the host's actor is of another kind (another name, level or
//    race: a Raider Scum where the host has a Raider Veteran), npcs.cpp switches the
//    guest's own off for the session and places a copy of the host's kind (level_swap),
//    the same way it already does for legendary enemies.
//
// INI sync_zones, zone_levels, zone_timers, zone_unvisited, sync_cleared, level_swap.
// Log lines start "zones:".
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::zones {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // any thread: whether we host the session
// Host, session thread, every tick: how our zones and locations stand, when they were read
// again since the last call.
struct Report {
    std::uint16_t           hostLevel = 0;
    std::uint32_t           hours = 0;
    std::vector<ZoneInfo>   zones;
    std::vector<PlaceState> places;
};
std::optional<Report> take();
// Guest, game thread: what the host's game holds.
void apply(const ZoneStates& z);
void apply(const PlaceStates& p);
// Guest, game thread: is our own actor (made from NPC record `ours`) another kind of enemy
// than the host's (record `hosts`), so that ours makes way for a copy of the host's?
bool otherKind(std::uint32_t ours, std::uint32_t hosts);
// Game thread, every frame.
void onFrame();
// The session is over (game thread): a guest's records get back what they held.
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::zones
