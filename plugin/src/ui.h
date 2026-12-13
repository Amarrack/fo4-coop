#pragma once
// The Co-op window and party frames. Called from the overlay between
// ImGui::NewFrame and ImGui::Render, on the render thread.

namespace wp::plugin::ui {

void draw(bool menuOpen, float scale);
// The window opened or closed: block or restore the game's controls.
void onMenuToggled(bool open);

}  // namespace wp::plugin::ui
