#pragma once
// Trading between players: a window where two players each put items on the table,
// both accept, and the items change hands.
//
// How a trade goes:
//  - Stand near another player and press the trade key (INI trade_key, default J), or
//    press TRADE next to their name in the Co-op window (F6). They see "X wants to trade"
//    and press the trade key to accept (it goes away by itself after half a minute).
//  - The window opens for both. Left: what you carry (not what you wear or hold; take it
//    off first). Click to put things on the table. Right: your offer and theirs.
//  - READY when you like what you see. Changing either offer takes both players'
//    "ready" back, so nothing can be swapped after you accepted. With both ready the
//    host says done, and each game takes what was given out of its own player's
//    inventory and adds what was received.
//  - CANCEL, the trade key, closing the Co-op window (F6), walking into a loading screen
//    or leaving the session ends the trade; nothing has moved until "done".
//
// The host keeps the one table of open trades (wp/trade.h in the core): a player is in
// one trade at a time, and "ready" only counts for the newest offers of both sides.
//
// A weapon or a piece of armour goes over with its own parts and legendary effect (the
// records of its parts, as for containers); the receiver's game builds the same one. A
// name the player gave it, and its condition in survival mods, do not travel. Keys,
// holotapes and what the game made while playing (ids FFxxxxxx) can't be traded.
// INI trade = 0 turns it off; trade_range is how near (meters) the other must be to ask.
#include <vector>

#include "coop_service.h"
#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::trade {

void configure(const Settings& s);   // any thread
// Session thread, every tick of a session: our own steps since the last call.
std::vector<Trade> take();
// Game thread: a step of a trade with us (from the host's table).
void apply(const Trade& t);
// Game thread, every frame: the trade key, our inventory while the window is open.
void onFrame();
// Render thread, between ImGui::NewFrame and ImGui::Render. True when the trade window
// is showing (the Co-op window then stays hidden).
bool draw(const CoopStatus& st, float scale, bool menuOpen);
// Render thread: the TRADE button next to a player's name in the Co-op window.
void ask(PlayerId who);
bool enabled();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::trade
