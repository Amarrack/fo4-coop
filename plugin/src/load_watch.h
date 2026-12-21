#pragma once
// Loading screens: each one is logged when it starts and ends ("loading:" lines, with
// where our character was and how long it took). One that lasts longer than
// load_stuck_seconds is logged as stuck every 30 s, and once per loading screen a
// hang-*.dmp (every thread's stack) is written next to the logs, so a loading screen that
// never ends can be traced to what the game waits on.
//
// Steam test of Dec 20: a guest fast traveled Red Rocket -> Sanctuary and the loading
// screen never ended; the log only showed the frames stopping after the travel autosave.
#include "settings.h"

namespace wp::plugin::load_watch {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)
bool loading();                      // a loading screen is up (any thread)
// How many loading screens have ended since the game started (any thread). A change means
// our character has just arrived somewhere: what the others did meanwhile is asked for.
int  loadsDone();

}  // namespace wp::plugin::load_watch
