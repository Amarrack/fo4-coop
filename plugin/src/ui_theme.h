#pragma once
// The Pip-Boy look for the Co-op window and party frames: the player's own HUD
// colour (Settings > Display > HUD Color), a dark phosphor panel with scanlines,
// highlight-bar buttons and segmented bars. No game files are shipped: fonts come
// from Windows (Bahnschrift, a condensed DIN face close to the game's, else Consolas).
#include <imgui.h>

namespace wp::plugin::ui::theme {

// Once, after ImGui::CreateContext and before the first frame. `pixelScale` is the
// screen height / 1080 at start, so text is rasterised at its real size.
void init(float pixelScale);

// Every frame: follows HUD colour changes (checked every couple of seconds).
void update();

ImU32 hud(float alpha = 1.0f);        // the HUD colour
ImU32 hudDim(float alpha = 1.0f);     // a darker shade of it, for secondary text and empty bars
ImVec4 hudVec(float alpha = 1.0f);
ImFont* titleFont();                  // larger heading font (or the default)
float fontScale(float uiScale);       // FontGlobalScale that gives `uiScale` with the loaded fonts

// Pip-Boy widgets.
void scanlines();                                      // over the current window
void titleBar(const char* title, const char* hint);    // big heading, hint at the right, rule below
void section(const char* label);                       // "PLAYERS ------" style rule
bool button(const char* label, float width = 0.f);     // text; a solid HUD bar with dark text when hovered
bool option(const char* label, bool selected);         // like button, stays lit when selected
void bar(float fraction, float width, float height, bool warnLow = true);  // segmented, like the HP bar

}  // namespace wp::plugin::ui::theme
