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
// Step two: the host's game is the truth. A box the game fills at random holds something
// else on every PC, so two players could each loot "their" stimpak. The host therefore
// tells what every container near any player holds (once, and again whenever that
// changes), and a guest makes its own container hold exactly that: what is missing is
// added, what is too much is taken away. INI container_truth.
//
// Not yet: bodies of enemies the host's game created, and a weapon's own mods when it
// has to be added on another PC (the others get the plain item). INI sync_containers.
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
// Session thread, every tick: are we the host, and (host) what our containers hold that
// the guests have not been told yet.
void setHost(bool host);
std::vector<ContainerContents> takeContents();
// Game thread (guest): everything a container holds in the host's game.
void applyContents(const ContainerContents& c);
// Game thread (host): someone joined, so everything is told again.
void playerJoined();
// Game thread, every frame: changes waiting for their container to load here, and the
// host's look at the containers around the players.
void onFrame();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::containers
