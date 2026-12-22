#pragma once
// Shots: what the game does when a bullet is fired and when it lands.
//
// Step one (this file now) only watches, so that per-bullet sync can be built on what
// the game really does: every projectile class's table is hooked at two points, "its
// start is set up" and "it hit something", and each is logged with who fired, from
// where, which way, with which weapon and ammo, and where it landed on what. Nothing in
// the game is changed. INI shot_probe.
//
// The tables are identified through the game's own type information before they are
// touched, and everything read from a projectile goes through a guarded copy, so a wrong
// guess about the layout shows up as "unreadable" in the log, not as a crash.
//
// Two things are acted on since the fifth Steam test: our own character's shots mark us
// as attacking (ownShotWithin, used for a guest's damage), and a projectile fired by
// another player's stand-in has its damage set to nothing (standin_shots_harmless),
// because that player's own game reports what the real shot did.
#include <chrono>
#include <vector>

#include "settings.h"

namespace wp::plugin::shots {

// Once, when the game's data is ready (game thread).
void install(const Settings& s);
// Every frame: writes what the hooks collected to the log.
void onFrame();
// Every frame (game thread): the other players' stand-ins that stand in our game now.
void setStandIns(const std::vector<RE::Actor*>& actors);
// Did our own character launch a projectile within this time? Any thread.
bool ownShotWithin(std::chrono::milliseconds span);
// Our own character's attack does something right now although no projectile starts (its
// grenade going off seconds after the throw): counts like a shot for ownShotWithin. Any thread.
void noteOwnAttack();

}  // namespace wp::plugin::shots
