#pragma once
// In a co-op session the Pip-Boy, the Esc menu and other menus don't pause the game.
//
// Nick (Dec 20): opening the Pip-Boy or the Esc menu froze his own world while the other
// player kept running around, and when the menu closed everything "caught up" at once.
// The game pauses for a menu because the menu carries the "pauses game" flag: when the
// menu goes on the menu stack the UI counts it (UI::menuMode) and the world stops while
// that count is above zero; when it comes off, the count goes down again.
//
// The flag is read both when the menu goes on and when it comes off, so it may only be
// changed while the menu is not on the stack. This module therefore swaps the creation
// function of each listed menu in the UI's menu table for one that calls the game's own
// and, in a session, takes the pause flags off the new menu before the UI pushes it:
// "pauses game", the frozen backdrop ("freeze frame") and, with menus_run_backdrop = 0, the
// blurred backdrop. A menu the game keeps alive between openings is set the same way on
// the first frame it is off the stack, and put back when the session ends.
//
// While such a menu is open the player's movement, looking and attacks are switched off
// through an input layer, as the paused game would (Dec 20 third test: you could walk
// around with the Esc menu open).
//
// The Pip-Boy is not created unpaused (it opened empty and got stuck that way). It opens
// paused as in the game; after menus_run_pipboy_delay_ms the game's own "set this open menu's
// pause flag" function takes the flag off (only once its opening animation is done), and
// when the Pip-Boy gets its hide message the flag goes back on first, so its closing runs as
// in the game. Dec 21 test: the live Pip-Boy took no input at all; now a key pressed while it
// runs live must reach it, else the controls lock comes off for it, else it pauses again.
//
// Outside a session nothing changes: menus are created with the game's own flags.
#include "settings.h"

namespace wp::plugin::menu_pause {

void configure(const Settings& s);  // once, before install
void install();                     // game thread; onFrame calls it on the first frame of play
void onFrame();                     // game thread, every frame

}  // namespace wp::plugin::menu_pause
