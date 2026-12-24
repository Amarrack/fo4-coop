#pragma once
// Power armor wear: what a suit goes through while its player is in it, on every PC (the
// wire message is SuitWear). Getting in and out is furniture.h's.
//
//  - Fusion core (INI sync_suit_wear, suit_core_plate, suit_core_warn). The charge of the
//    core that powers our own character's suit (the game's own "PowerArmorBattery" value,
//    0-100) is read four times a second and told whenever it changes by a whole percent. On
//    every other PC it shows as a thin bar under that player's health bar on the nameplate,
//    and a line on screen says when a friend's core runs low (10%) and when it is empty.
//  - Broken pieces (INI suit_pieces). When an armor piece breaks, the game takes it off the
//    frame. The pieces still on our own frame are told whenever they change; every other PC
//    takes the missing ones off its stand-in of this player (they stay with the frame, as a
//    broken piece does) and puts a repaired one back on. A stand-in wears its own game's copy
//    of the frame, so pieces are matched by the part of the body they cover, not by record:
//    a piece only comes off when its player wears nothing there any more.
//  - Jetpack (INI sync_jetpack, jetpack_sound, jetpack_sound_form). Our own character's
//    jetpack counts as firing from the 'jetpackStart' animation event until the stop event,
//    or until the character has landed or left the suit. The animation events themselves
//    already travel to the stand-in (anim_events.h), which is what shows the flames of the
//    jetpack on its back; this adds the thrust sound, which the game only plays for its own
//    player (record jetpack_sound_form, the game's JetpackThrustSound default
//    OBJRocketPackLPM), placed at the stand-in for as long as its player's jetpack fires.
//
// Not covered: the charge of the core left in a frame its player got out of (each game's
// copy of the frame keeps its own core), and how damaged a piece is before it breaks.
// Log lines start "suit:".
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::suit {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: our own suit when it changed since the last call
// (and once at the start).
std::optional<SuitWear> take();
// Game thread: another player's suit (or how it stood before we joined). `who`: their name.
void apply(const SuitWear& wear, const std::string& who);
// Game thread: that player left.
void playerLeft(PlayerId id);
// Game thread, every frame.
void onFrame();
// Game thread: the fusion core charge of that player's suit in percent; -1 = not in a suit,
// not known, or suit_core_plate is off (nameplates.h).
int coreOf(PlayerId id);
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab and the debug summary. Any thread.
std::vector<std::string> debugLines();

}  // namespace wp::plugin::suit
