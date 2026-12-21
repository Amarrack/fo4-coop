#pragma once
// Settlement building: what a player builds, moves, scraps or stores in workshop mode
// happens in every other game too, and the host's settlement is the one everyone sees.
// (Nick, Dec 21: "We also went into settlement mode, nothing we did synced up. I scrapped
// and it was still there for him so he could scrap it.")
//
// Our side: the game announces every object placed, moved and destroyed (scrapped or
// stored) in workshop mode; each goes to the others. As a second way to notice, should
// those announcements not come in this build of the game, the built objects around us are
// looked at twice a second while the workshop menu is open: a new one, one that stands
// elsewhere, one that is gone.
//
// Their side: an object of the world itself (a wrecked house, a tree, a tire) has the same
// id in every game, so the same one is switched off or moved. Something built while
// playing has another id in every game: it is named by the player whose game built it and
// its id there, every other game places one of the same record at the same spot, ties it
// to the same workbench (so it can be moved and scrapped there too) and remembers which
// of its own references that is. What isn't loaded here yet is done when it is.
//
// The host's world is the truth (workshop_host_world): the host's game also tells what
// stood in a settlement before the session, and which objects of the world its save has
// scrapped there. A guest takes one of its own that stands at the same spot as the same
// object, places what it lacks, and hides what only its own save had built there until
// the session ends. The host's session keeps all of it for whoever joins later and for a
// guest past a loading screen, and drops a change to something that is already gone.
//
// Materials (workshop_materials): the workbench's contents are the host's (containers.h).
// What a guest's scrapping puts into its own workbench, and what its building takes out,
// is told to the host as a change of that container, so the party pays and earns once.
//
// Not covered: wires and what is powered, built turrets and other actors, settlers and
// what they are assigned to, the settlement's ratings on a PC that only holds a copy of
// an object (beds, food, defence count where the object was really built), and objects of
// the world a guest's own save scrapped before the session (they stay gone for it).
// INI sync_workshop. Log lines start "workshop:".
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::workshop {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: what our own game built, moved or removed
// since the last call (and, as the host, what stood before). `we`: our player id.
std::vector<WorkshopChange> take(PlayerId we, bool host);
// Game thread: another player's change, or how it stood before we joined.
void apply(const WorkshopChange& c);
// Game thread, every frame.
void onFrame();
// The session is over (game thread): what we hid of our own is shown again.
void clear();
// Game thread: is this reference tied to a settlement's workbench (something built there)?
// The loose-object sync leaves those to us.
bool tied(RE::TESObjectREFR* ref);

}  // namespace wp::plugin::workshop
