#pragma once
// Scripted scenes: a Vertibird landing, Diamond City's gate going up, Liberty Prime's walk,
// two townspeople arguing. The game runs each as a "scene" of a quest: a list of phases in
// which actors walk to marks, say lines and scripts fire.
//
// Where the actors are and what they do already comes from the host (npcs.h), and quest
// stages are the party's (quests.h), so most scenes start in every game by themselves when
// their stage is set. What was missing: a scene only the host's game started (from a
// trigger, a package, a condition only true there) never ran on a guest, so its lines were
// never heard and its scripts never ran there; and a scene a guest's game could not finish
// (its actors stand where the host has them, not where the guest's scene wants them) hung
// there forever.
//
// So the host's game is the one that says which scenes play:
//  - Host: a few times a second every scene of the game is looked at. One that started,
//    moved on a phase or ended is told to the guests (StoryEvent Scene), and one that
//    still plays is told again every few seconds.
//  - Guest: a scene the host started that ours has not started by itself a moment later
//    is started here (Scene.Start), so its lines are heard and its scripts run. A scene
//    the host's game has ended that still plays here after scene_stop_after seconds is
//    ended here too (Scene.Stop).
//
// Left alone: radio stations (radio.h puts them in step), talks with a player in them
// (talks.h: one player per talk), random encounters (encounters.h), and the quests in
// scene_skip (the pre-war intro by default).
// Not covered: jumping into the middle of a scene that is already far along when a guest
// comes near (it is only started here while the host's is in its first phases); the
// offer to follow a player a scene takes somewhere else (Vertibird rides, the Institute).
// INI sync_scenes, scene_stop_after, scene_skip. Log lines start "scenes:".
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::scenes {

void configure(const Settings& s);  // any thread
void install();                      // once, when the game's data is ready (game thread)
void setHost(bool host);             // session thread, every tick
// Session thread, every tick of a session (host): scenes that started, moved on or ended.
std::vector<StoryEvent> take();
// Game thread (guest): what the host's game says about one scene.
void apply(const StoryEvent& e);
void onFrame();  // game thread
void clear();    // session over (game thread)

}  // namespace wp::plugin::scenes
