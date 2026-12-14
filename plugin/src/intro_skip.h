#pragma once
// Intro skip: on a new game, the player creates their character at the mirror, picks
// S.P.E.C.I.A.L., and goes straight to post-war Sanctuary, skipping the rest of the
// pre-war morning, Vault 111 and the cryo sequence.
//
// The skip itself is a list of console commands in WastelandParty.ini
// (intro_skip_commands), run in order with optional "wait <seconds>" steps, so the
// quest stages it sets can be adjusted without a new build. Every command and the
// stages of the intro quests before and after are written to the log (category core).
#include <string>
#include <vector>

namespace wp::plugin {
struct Settings;
}

namespace wp::plugin::intro_skip {

void configure(const Settings& s);
void install();     // at kGameDataReady: listens for the character creation menus
void onNewGame();   // F4SE kNewGame: arms the skip if the intro is at its start

// Runs one console command as if typed in the console (main thread only).
void runConsole(const std::string& command);

}  // namespace wp::plugin::intro_skip
