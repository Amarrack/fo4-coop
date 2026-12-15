#pragma once
// Frame rate, the game's own clock and the physics step.
//
// Fallout 4 steps its physics by a fixed slice of time per frame (the [HAVOK] fMaxTime
// setting, one sixtieth of a second), so above 60 frames a second physics runs too fast.
// In co-op two PCs at different frame rates would then disagree about every moving
// object. This module:
//   - measures the real frame rate and how fast the game's own clock runs against real
//     time (1.00 = right; the number says whether game speed is tied to the frame rate);
//   - finds the installed high-FPS fix (High FPS Physics Fix, Nexus mod 44798, which
//     unties both physics and game speed from the frame rate) and leaves the physics
//     to it. Co-op requires it on every PC (INI require_high_fps_fix): without it
//     nobody hosts or joins, see sessionBlocker();
//   - only when that requirement is switched off: above 60 frames a second, sets the
//     physics step to the real frame time (INI physics_step = auto), the same thing
//     the well-known manual INI tweak does for one fixed frame rate.
// Everything co-op sends is timed in real seconds, never in frames, so players at
// different frame rates stay in sync as long as each game's clock is right.
#include <string>

#include "settings.h"

namespace wp::plugin::frame_pace {

void configure(const Settings& s);

// File name of the loaded high-FPS fix ("HighFPSPhysicsFix.dll"), empty when there is
// none. Any thread; valid once the game's data is loaded (all F4SE plugins are in then).
std::string installedFix();
// Why this game may not host or join a session, in words for the player; empty when it
// may. Any thread.
std::string sessionBlocker();
void onFrame();  // game thread, every frame the game runs

struct Stats {
    float       fps = 0;          // over the last ten seconds
    float       worstMs = 0;      // longest frame in them
    float       gameClock = 0;    // game seconds per real second (1.00 = right), 0 = not measured yet
    float       physicsStepMs = 0;   // the game's physics step now, 0 = setting not found
    float       stockStepMs = 0;     // ... and as the game had it
    bool        ours = false;        // we are setting the step
    std::string otherFix;            // file name of an installed high-FPS fix, or empty
};
Stats stats();
// One line for the log and the F6 debug summary.
std::string describe();

}  // namespace wp::plugin::frame_pace
