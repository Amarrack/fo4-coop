#pragma once
// Co-op VATS, Fallout 76 style: in a session VATS never slows the world.
//
// Nick (Dec 20): "We should also start adding the fallout 76 style vats." The design doc
// (Co-op VATS) says: in co-op VATS never slows time, for anyone; it still locks on with a hit
// chance per body part, firing costs AP as usual, perks and criticals keep working; single
// player is unchanged.
//
// Single-player VATS slows the whole game while you pick targets (game setting
// fVATSTimeMultTargetSelect, 0.04 = the world runs at 4%) and while the shots play out,
// and while it is open the player takes only 10% of incoming damage (fVATSPlayerDamageMult
// 0.1). In co-op one player's slow motion would make their game fall behind everyone
// else's, and 90% damage reduction in real time would make VATS a shield.
//
// Step 1, this module:
// - When a session starts, the game settings in vats_settings are set (default: no time
//   slowdown while targeting, full damage taken). Each one's old value is kept and put
//   back when the session ends. A name the game does not have is logged and skipped.
// - Time guard: while VATS is open or playing shots in a session, the game's global time
//   multiplier is set back to 1 whenever something lowered it (the shot playback and kill
//   cams have their own slow motion that no setting name is known for).
// - Probe: "vats:" lines when VATS opens and closes and once a second while it is open:
//   time multipliers, VATS mode, the VATS slowdown fields, the target, AP and critical meter.
//   They tell the next step (fire on the trigger without the cinematic playback) what the
//   game does in real time.
//
// Step 2: shots without the cinematic camera (INI vats_no_cinematic). When VATS plays the
// queued shots the game cuts to a cinematic camera and, on a kill, a kill cam. In a
// session the view is put back to the player's own (first or third person, whichever it
// was before VATS) as soon as the playback starts; VATS still aims and fires the shots.
// The probe lines carry the camera state and how often it was put back.
//
// Outside a session nothing changes.
#include "settings.h"

namespace wp::plugin::vats {

void configure(const Settings& s);  // once, before the first frame
void onFrame();                     // game thread, every frame
// The game's own slow-time numbers (what a chem like Jet sets): the world's and the
// player's. Both -1 when they can't be read. Game thread. (For the fx.h log lines.)
void magicSlowdown(float& world, float& player);

}  // namespace wp::plugin::vats
