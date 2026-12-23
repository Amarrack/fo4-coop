#pragma once
// Pings: mark a spot, an enemy or a thing for the party.
//
// Look at something and press the ping key (INI ping_key, default G). Every player in the
// same area sees a marker there for a while (ping_seconds), with who set it and how far it
// is; a marker that is off screen sits at the edge of the screen in its direction.
//  - An actor under the crosshair is marked itself: red for one hostile to you, and the
//    marker follows it until it dies or the time is up.
//  - Otherwise the marker goes where the line of sight ends (a wall, the ground), found
//    with the game's own ray pick (INI ping_ray; without it, where the line meets the
//    ground level of your feet, or 30 m ahead).
//  - Holding the key for half a second takes your own markers away for everyone.
// A player has at most three markers; a fourth replaces the oldest.
//
// The actor is named by the host's id for it (npcs::hostIdOf), so a marker on an enemy
// the host's game created while playing lands on the right copy in every game.
#include <vector>

#include "coop_service.h"
#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::pings {

void configure(const Settings& s);   // any thread
// Session thread, every tick: who we are, and our own marks since the last call.
void setRole(PlayerId we, bool host);
std::vector<PartyPing> take();
// Game thread: another player's mark.
void apply(const PartyPing& p);
// Game thread, every frame: the key, and where each marker is now.
void onFrame();
// Render thread, between ImGui::NewFrame and ImGui::Render.
void draw(const CoopStatus& st, float scale);
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::pings
