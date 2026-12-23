#pragma once
// Random encounters, the same one in every game.
//
// Which encounter shows up at a spot is rolled by the game: the box's script asks the
// story manager, and the story manager picks one of many quests at random. Only the
// host's game rolls (triggers.h holds a guest's boxes back). This module makes a guest's
// game run the very encounter the host's rolled, so that its characters have their lines
// and their trade on the guest's PC too (Gene sells his dogs to both players) and the
// things it sets up (a camp, a body with mines around it) are there as well:
//
//  - Host: every random-encounter quest its game starts is told to the guests (Encounter):
//    the quest, the box it started from, and which references fill its roles.
//  - Guest: the story manager may start that quest and no other random-encounter quest
//    (TESQuest::AcceptVisitor is hooked: any other one is passed over), and the box's script
//    is told what it missed (triggers::releaseEncounterBox), so it asks the story manager
//    like the host's did and gets the same quest.
//  - Guest: the references that fill the same role in both games are paired (npcs::pair):
//    our own game's actor of a role shows the host's actor of that role (no copy is
//    placed), and things are known under the host's id.
//
// Settlement attacks and the Minutemen's radiant quests are rolled the same way (the
// settlement script and Preston ask the story manager), so they get the same treatment
// (host_quests, host_quest_names): a guest's game passes them over unless the host's game
// runs them. A settlement attack the host's game runs is then asked of the guest's game at
// the same workbench, and its attackers are paired with the host's by role.
//
// INI encounter_sync, encounter_mirror, encounter_skip_code, host_quests, host_quest_names.
#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::encounters {

void configure(const Settings& s);  // any thread
void install();                     // once, when the game's data is ready (game thread)
void onFrame();                     // game thread, every frame
// Session thread, every tick.
void setRole(bool guest, bool host);
// Session thread (host): what to tell the guests.
std::vector<Encounter> take();
// Game thread (guest): the host's word about one of its encounters.
void apply(const Encounter& e);
// A random-encounter quest by its editor ID ("RE" and a capital letter). Any thread.
bool isEncounterQuestId(const char* editorId);
// Game thread, guest: the host's encounter that runs in our game too (its stages are shared).
bool mirrored(std::uint32_t quest);
// The session is over (game thread).
void clear();
// Lines for the F6 Debug tab (any thread).
std::vector<std::string> debugLines();

}  // namespace wp::plugin::encounters
