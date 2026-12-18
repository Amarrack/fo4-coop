#pragma once
// Containers: what a player takes out of or puts into a container of the world (a box,
// a safe, a locker, a workbench) is done to the same container in everyone else's game,
// so nobody finds what another player already took.
//
// Step one (this file): the game announces every move of items between two inventories;
// the ones between our own character and a container of the world are sent, and the
// others do the same to their own container (console additem / removeitem on it). A
// container another game hasn't loaded yet gets it when it loads there. The host also
// remembers the sum for whoever joins later.
//
// Not yet: containers whose contents each game rolls at random can start out different
// on two PCs (then only the items both have are taken away), bodies of enemies the host's
// game created, and a weapon's own mods (the others get the plain item). INI
// sync_containers.
#include <vector>

#include "settings.h"
#include "wp/messages.h"

namespace wp::plugin::containers {

void configure(const Settings& s);   // any thread
void install();                      // once, when the game's data is ready (game thread)
// Session thread, every tick of a session: our own changes since the last call.
std::vector<ContainerChange> take();
// Game thread: another player's change (or one from before we joined).
void apply(const ContainerChange& c);
// Game thread, every frame: changes waiting for their container to load here.
void onFrame();
// The session is over (any thread).
void clear();

}  // namespace wp::plugin::containers
