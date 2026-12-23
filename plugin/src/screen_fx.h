#pragma once
// Screen effects that got stuck: blur, depth of field, a forced weather.
//
// First Steam test (Dec 16): on characters made with the intro skip everything further
// than about three metres was blurred, with Depth of Field off in the options, and the
// blur was kept by the save. The pre-war part of the game switches such effects on and a
// later stage of the intro switches them off again; the skip jumps over that stage.
//
// Which effect it is could not be read from that test's logs, so this does two things:
//  - It writes what the screen is doing into the log ("screen:" lines): the depth of field
//    of the area and of the effects on top, the blur values, the weather and whether a
//    weather is forced. Once a few seconds after every load, and before and after a clean-up.
//  - The clean-up switches off everything of that kind: every screen effect record of the
//    game is stopped, the aiming depth of field is stopped, a forced weather is released
//    and the character-creation mode is ended. It runs at the end of the intro skip, from
//    the FIX BLURRY SCREEN button on the F6 Debug tab, and by itself after a load when a
//    weather is still forced on a character whose intro is over (fix_blur).
//
// Every game function used here is asked about in the Address Library first, and every
// read of game memory is guarded.
#include <cstdint>
#include <string>

#include "settings.h"

namespace wp::plugin::screen_fx {

void install(const Settings& s);           // once, at start-up
void onGameLoaded(bool newGame);            // any thread: a save was loaded or a new game began
void clearStuck(const char* why);           // game thread
void requestClear(const char* why);         // any thread (the F6 button)
std::string stateLine();                    // game thread: what the screen is doing right now
std::uint32_t currentWeather();             // game thread: the weather record now showing, 0 = unknown
// The sky's weather, a forced one and the weather region it is in, as form ids (0 = none).
struct SkyFacts {
    bool          known = false;
    std::uint32_t weather = 0, forced = 0, region = 0;
};
SkyFacts skyFacts();                        // game thread
// Game thread: the weather record casts a spell on who stands under it (a radiation
// storm's rads with each lightning strike).
bool weatherHarmful(std::uint32_t weather);
// Game thread: 1 = the weather is in the list of the climate our sky is using now, 0 = it
// is not, -1 = unknown (no sky, no climate, an empty list).
int weatherInClimate(std::uint32_t weather);
bool blurStuck();                           // game thread: an effect blurs everything from close up
// The two halves of the clean-up, for the intro skip (see intro_skip.cpp).
void stopEffects(const char* why);          // game thread: screen effect records, aiming blur, forced weather
void endCharacterCreation(const char* why); // game thread: the script calls that end character-creation mode

}  // namespace wp::plugin::screen_fx
