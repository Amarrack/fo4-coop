#pragma once
// The radio, in step for the whole party (Nick, Dec 20: "The radios still aren't synced up
// so we aren't hearing the same thing at the same time").
//
// How the game plays a station (read from Fallout4.esm and its scripts): a station is a
// quest (RadioDiamondCity, 0001FA58) whose scenes are lists of radio actions. Each radio
// action says one line of a topic: a song, a DJ link, the news. Most topics hold many
// lines flagged "random" (Diamond City Radio's song loop, topic 00087749 of scene
// DiamondCityRadioMusicScene2, holds 41 songs), and each game picks one by itself, so every
// PC played a different song, started whenever its own scene got there.
//
// Host: when a radio action of our game starts (BGSSceneActionRadio::StartAction, hooked
// in its vtable), we pick the line ourselves, the way the game does (the first line whose
// conditions hold; among a run of random lines, any of those whose conditions hold), make
// the game play that one (every other line of the topic is marked "say once, already said"
// for the moment, and the chosen line's conditions are set aside) and tell the guests:
// scene, topic, line and phase.
// Guest: the next time that radio action starts in our game, it plays the host's line the
// same way (its conditions set aside: our song history differs from the host's). When our
// game does not start it within ~1 s (our scene is somewhere else, or ran ahead and picked
// its own line), and the line starts the scene (phase 0, as the song loop does), we stop
// the scene (and any other radio scene of the same station that is playing here) and start
// it again: it starts on the host's line, in step.
// A guest who joins half way through a song hears the station catch up at the next song.
// INI radio_sync. Log lines start "radio:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::radio {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick: what we are in the session now.
void setRole(bool guest, bool host);
// Session thread, host: radio lines our game started since the last call.
std::vector<RadioLine> take();
// Game thread, guest: a radio line started in the host's game.
void apply(const RadioLine& line);
// Game thread, every frame.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::radio
