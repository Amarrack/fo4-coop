#pragma once
// One-off animations (jump, attack, weapon draw, reload, sprint start ...). The game
// starts each of them by sending a named event to the character's animation graph.
// We watch the events our own player's graph accepts and pass their names on; every
// other PC replays them on this player's stand-in.
#include <string>
#include <vector>

namespace wp::plugin::anim_events {

// INI: anim_events (on/off) and anim_event_skip (names never sent).
void configure(bool enabled, const std::vector<std::string>& skip);
// Game thread, once the player exists: hooks the player's graph holder (once).
void ensureHooked(RE::PlayerCharacter* player);
// Any thread: the events accepted since the last call, oldest first.
std::vector<std::string> take();

}  // namespace wp::plugin::anim_events
