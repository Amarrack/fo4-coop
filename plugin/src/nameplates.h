#pragma once
// Nameplates over the other players' heads: their name and a health bar, so you can see
// how a friend is doing without looking at the party frames.
//
// Nick (Dec 20): "add nameplates above our characters that fades from a distance as you
// get further away. It would help seeing the other players health."
//
// - Game thread, every frame (onFrame): where each stand-in's head is, how far it is
//   from us, and whether a full-screen menu (Pip-Boy, pause, loading, containers,
//   trading, terminals ...) is open. Kept in a small snapshot.
// - Render thread, inside the overlay frame (draw): the snapshot is projected onto the
//   screen with the game's own camera, at the moment the frame is presented, and drawn
//   with ImGui behind the Co-op window. Fully shown up to nameplate_fade_start meters,
//   fading out until nameplate_fade_end, and a little smaller the further away.
// - Down players: the plate turns red and says DOWN. Low health (a quarter or less):
//   the bar turns red, like the party frames.
// - Status (status.h): radiation shows as the dark red far end of the bar, and a smaller line
//   under the bar names crippled limbs, radiation, addictions and illnesses.
// - Plates show through walls; there is no line-of-sight check yet.
#include "coop_service.h"
#include "settings.h"

namespace wp::plugin::nameplates {

void configure(const Settings& s);
// Game thread, every frame.
void onFrame();
// Render thread, between ImGui::NewFrame and ImGui::Render.
void draw(const CoopStatus& st, float scale);

}  // namespace wp::plugin::nameplates
