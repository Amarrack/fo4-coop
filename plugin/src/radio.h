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
// What a station does when nobody hears it (Dec 21 logs, both PCs): its radio actions start
// and end in the same frame, ~20 lines a second over all the stations (the relay towers'
// distress calls, the Eyebot, Diamond City Radio while not tuned in). Only a line someone
// hears plays for its real length. So a line still playing kLiveAfter (250 ms) after it
// started is a heard one, and its station (quest) counts as heard for 30 s after.
//
// Host: when a radio action of our game starts (BGSSceneActionRadio::StartAction, hooked
// in its vtable, called on the game's worker threads), we pick the line ourselves, the way
// the game does (the first line whose conditions hold; among a run of random lines, any of
// those whose conditions hold), and make the game play that one (every other line of the
// topic is marked "say once, already said" for the moment, and the chosen line's conditions
// are set aside). Then, only for stations heard here:
// - as the line starts (station already heard): scene, topic, line, phase, liveMs 0;
// - once it has played 250 ms: the same with liveMs = how long ago it started.
// Guest: a "starts now" line is played by our game when that radio action starts (a guest
// in step is a little behind the host, so it comes first). A "heard" line puts our station
// in step, if we hear that station too (stations nobody hears here are left alone):
// - our game plays that very line of that scene: in step;
// - our game plays another line of the station, or has not started the host's line within
//   1 s: when the host's line starts its scene (phase 0, as the song loop does), we stop the
//   scene (and any other radio scene of the same station that is playing here) and start it
//   again: it starts on the host's line. Else we wait for the station's next song.
// A guest who tunes in (or joins) half way through a song hears the station catch up at the
// next song.
// Dec 21 fix: before, every line of every station went to the guests and any one their game
// did not play at once started its scene over: the guests' relay tower scenes restarted
// every ~12 s, and a song a guest was listening to was cut whenever the host's (unheard)
// copy of the station moved on.
// Dec 21 (second test): a guest's Diamond City Radio went silent for good after its scene
// was started over: Start came while the stopped scene was still ending, and was ignored.
// Now Start is made once the scene is over, asked again (ForceStart) every 2 s until the
// scene or another scene of the station plays (6 tries, then an error in the log), and a
// scene that stops its quest when it ends is never stopped. Each heard line also logs the
// sound the game really played, to compare host and guest.
// INI radio_sync, radio_restart. Log lines start "radio:".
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
