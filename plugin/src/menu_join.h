#pragma once
// JOIN GAME on the main menu (Nick's ask, Dec 24): an entry drawn over the game's main
// menu that opens one screen: the Steam friends who host a WastelandParty game right now,
// then which of your characters to bring (or a new one). Choosing loads that character's
// newest save (or starts a new game, which the intro skip takes to Sanctuary) and joins the
// friend by itself as soon as the game is loaded.
//
// The entry is drawn with the overlay, not added to the game's own menu file: nothing of
// the game is replaced, so other menu mods keep working. It opens with a click or with the
// Co-op key (F6). INI: main_menu_join = 0 turns it off.
#include <string>

namespace wp::plugin {
struct Settings;
}

namespace wp::plugin::menu_join {

void configure(const Settings& s);

// Render thread, between ImGui::NewFrame and Render. `windowOpen`: the Co-op key was pressed.
// True when the Join Game screen is up, so the Co-op window is not drawn as well.
bool draw(bool windowOpen, float scale);
// Render thread: the entry on the main menu is showing and wants the game's own cursor.
bool wantsMenuCursor();
// The Co-op window opened or closed (render thread).
void onWindowToggled(bool open);

// F4SE kNewGame / kPostLoadGame: the game the player chose is there.
void onGameStarted(bool newGame);
// Game thread, every frame: joins the chosen friend once the game is ready for it.
void onFrame();

}  // namespace wp::plugin::menu_join
