#pragma once
// Intro skip: on a new game, the player creates their character at the mirror, picks
// S.P.E.C.I.A.L., and goes straight to post-war Sanctuary, skipping the rest of the
// pre-war morning, Vault 111 and the cryo sequence. The film before the mirror and the talk
// at the mirror are skipped too, and the new character gets a 10mm pistol and 60 rounds.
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
void afterLoad();   // F4SE kPostLoadGame: a few seconds later, turns the radios on in a game
                    // an older build's skip left "still in the vault" (MQ102 stages 10, 15)

// From the new game's start until the skipped character stands in Sanctuary and the skip
// is finished. False when no skip is running (a loaded game, skip_intro = 0). Any thread.
bool busy();

// Runs one console command as if typed in the console (main thread only).
void runConsole(const std::string& command);

}  // namespace wp::plugin::intro_skip
