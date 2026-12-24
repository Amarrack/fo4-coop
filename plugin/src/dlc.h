#pragma once
// The official DLC in our game: which of them are loaded, their records by plugin name,
// and the parts of the world they add.
//
//  - Our load order (every plugin with its number), read once the game's data is loaded.
//    The session sends the host's to every guest, which matches record ids to its own by
//    plugin NAME (core's load_order.h), so players who own different DLC or different
//    Creation Club content still mean the same robot part or Nuka-World gun.
//  - form(): a DLC's record by the id it has inside its own file, whatever number the
//    plugin got in this game. 0 when the DLC isn't loaded.
//  - Regions: the Commonwealth, the Island (Far Harbor) and Nuka-World are worlds of their
//    own; nobody walks from one to another. A respawn stays in the region the party fell
//    in: at a settlement owned there, or else where everyone first arrives (Far Harbor's
//    dock, Nuka-World's station).
//
// Record ids below were read from DLCCoast.esm, DLCNukaWorld.esm, DLCRobot.esm and
// DLCworkshop03.esm (Dec 23).
#include <cstdint>
#include <string>

#include "wp/load_order.h"

namespace wp::plugin::dlc {

// Once, when the game's data is loaded.
void dataLoaded();

const LoadOrder& loadOrder();
std::uint8_t     mask();
bool             has(Dlc d);
// `localId`: the record's id inside the DLC's file (its last six digits).
std::uint32_t    form(Dlc d, std::uint32_t localId);

enum class Region : std::uint8_t { Unknown, Commonwealth, FarHarbor, NukaWorld };
// By the worldspace a spot outdoors is in (0 and small worlds of the main game: Commonwealth).
Region      regionOfWorld(std::uint32_t worldForm);
const char* regionName(Region r);
// For a party frame: "Far Harbor" / "Nuka-World" when `area` (see PlayerArea) is one of a
// DLC's worlds outdoors, or of a DLC our game doesn't have; empty otherwise.
std::string areaLabel(std::uint32_t area);

// The record a settlement's workbench is placed from: the main game's, or a DLC's own.
bool          isWorkbenchBase(std::uint32_t baseForm);
// Where a party that owns no settlement in `r` regroups; 0 = no such place (the caller's own).
std::uint32_t arrivalPlace(Region r);

}  // namespace wp::plugin::dlc
