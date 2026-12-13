#pragma once
// Draws Dear ImGui over the game by hooking the swap chain's Present, and routes
// keyboard and mouse to it while the Co-op window is open.

namespace wp::plugin::overlay {

void install(int menuKey);   // once, after the renderer exists (kGameDataReady)
bool isOpen();
void setOpen(bool open);     // safe from the render thread

}  // namespace wp::plugin::overlay
