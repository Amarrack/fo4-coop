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
// Any thread: is our own character's jetpack firing? Set when our animation takes
// 'jetpackStart' (what the game's jetpack-start animations send, Fallout4.esm idles
// MTJetpackStart, WeaponJetpackStart, MeleeJetpackStart, PowerArmorJetpackStart) and cleared
// at 'startUpwardDrift' (the jetpack-stop animations) or by jetpackOver() (suit.h, when the
// character has landed or left its suit).
bool jetpackFiring();
void jetpackOver();
// Game thread, every sample of our own character. A character that goes down in a
// crouch gets up with its animation still crouched while the game counts it as standing:
// the crouch key then asks for "crouch" again, the animation refuses, and the player is
// stuck (Dec 22 test). Ends that crouch after getting up, and whenever a crouch is
// refused while the game has us standing. INI fix_stuck_sneak.
void watchSneak(RE::PlayerCharacter* player, bool down, bool enabled);

}  // namespace wp::plugin::anim_events
