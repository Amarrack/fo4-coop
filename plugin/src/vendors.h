#pragma once
// Vendors: what a trader has for sale, the caps in their till and what players sold them
// are the same in every player's game, and every player can trade with the same vendor at
// the same time (each in their own barter screen).
//
// A vendor's goods lie in a chest of their vendor faction, in a place of the world that
// is never loaded. containers.h treats these chests like any container near a player,
// only that they need not be loaded: each buy or sale (a move between our character and
// the chest) is done to the same chest in every game, and the host's game tells what the
// chest of every vendor near any player holds, once and whenever that changes (a restock
// too), and guests make theirs hold exactly that. Where the host's game has not filled a
// chest yet, the first player to open that vendor's goods decides what was in it.
//
// This file knows which chests these are. INI sync_vendors. Log lines start "vendors:".
#include <cstdint>
#include <vector>

#include "settings.h"

namespace wp::plugin::vendors {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Is this reference a vendor's chest? Any thread.
bool isChest(std::uint32_t ref);
// Game thread: the chests of the vendors standing within `meters` of any player.
std::vector<RE::NiPointer<RE::TESObjectREFR>> chestsNear(float meters);
// Any thread: our own character bought (`count` below zero: out of the chest) or sold.
void noteTrade(std::uint32_t chest, std::uint32_t item, std::int32_t count);
// Game thread, every frame (a summary line now and then).
void onFrame();

}  // namespace wp::plugin::vendors
