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
// What a station does (Dec 21 logs of three tests, both PCs):
// - Nobody tuned in: it runs through its lines without playing them (each starts and ends
//   in the same frame, ~20 lines a second over all the stations).
// - A player tunes in (Pip-Boy radio): the station starts over, from its tune-in scene,
//   and then plays in real time. So each PC's station was wherever its own player's
//   tuning in put it: in the third test the guest tuned in 11 minutes after the host and
//   was half a cycle away for the rest of the session.
// - A song is not a long line. The line that picks the song lasts about 4 s (it has no
//   voice: the action's fail timer ends it) and the song then plays for minutes with no
//   line running. So "heard" cannot be "a line played in the last 30 s" (the rule until
//   this fix, which made a guest count as not listening during every song, so its station
//   was never put in step): a station is heard from its first line that plays for real
//   (still playing after 250 ms) until one of its lines ends at once again.
//
// Host: when a radio action of our game starts (BGSSceneActionRadio::StartAction, hooked
// in its vtable, called on the game's worker threads), we pick the line ourselves, the way
// the game does (the first line whose conditions hold; among a run of random lines, any of
// those whose conditions hold), and make the game play that one (every other line of the
// topic is marked "say once, already said" for the moment, and the chosen line's conditions
// are set aside). Then, only for stations heard here:
// - as the line starts: scene, topic, line, phase, liveMs 0 ("ask for this line");
// - once it has played 250 ms: the same with liveMs = how long ago it started ("the
//   station is here now").
// Guest: the first kind only tells our game which line to ask for when that radio action
// starts here. The second kind is what our station follows, if we hear that station too:
// - our game started that same action (scene, phase, topic) within 1.5 s: in step;
// - our game is on the host's line before this one: it is a moment behind, and has 1.5 s
//   to start this one;
// - anything else: out of step. When the host's line is the first of its scene (phase 0:
//   the DJ's links and the song picks are), every scene of the station playing here is
//   stopped and the host's scene is started: it plays the host's line now, a few tenths of a
//   second behind the host. Otherwise we wait for the host's next scene start (at most a
//   song or two). Another scene of the station that starts up meanwhile (a stopped scene
//   can start the next one as it ends) is stopped: one voice per station.
// From then on both games play the same lines of the same lengths, so the station stays
// in step by itself; every line is checked again, and a station that drifted is put in
// step at the host's next scene start.
// Stop and Start are Papyrus Scene calls. Third test: "Stop REFUSED" on the song scene and
// the DJ scene: the VM refuses a call on a form with no script object, and the game binds
// one only to scenes that carry scripts. We bind one and ask again.
// Start is made once the stopped scenes are over, asked again (ForceStart) every 2 s until
// the scene plays (6 tries, then an error in the log); a scene that stops its quest when it
// ends is never stopped.
// Not known yet (no test heard a forced line on both PCs): whether the game takes the line
// we ask for while the station is heard (unheard, it does: every one was seen taken). The
// log now tells: each line and each sound-only radio action logs what it plays (sound,
// length) while it plays and when it ends, on both PCs. If a guest's game picks its own
// song, the next line comes at another moment and the station is put in step again.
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
