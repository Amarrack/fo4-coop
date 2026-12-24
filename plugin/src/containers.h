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
// A player who runs off to where the host's game has nothing loaded is out of the host's
// reach: there the guest tells what its own containers hold, the host keeps that word
// (and what is taken from it afterwards), passes it on to the other guests, and makes
// its own container hold the same when it gets there. Whoever is at a box first decides
// what was in it; from the moment the host's game has it loaded, the host's counts again.
//
// Not yet: bodies of enemies the host's game created, and a weapon's own mods when it
// has to be added on another PC (the others get the plain item). INI sync_containers.
#include <cstdint>
#include <map>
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
// Session thread, every tick: are we the host, and what our containers hold that the
// others have not been told yet.
void setHost(bool host);
std::vector<ContainerContents> takeContents();
// Game thread: everything a container holds in another player's game.
void applyContents(const ContainerContents& c);
// What living actors carry (INI npc_loot, see NpcLoot). Session thread, host: what ours
// carry that the guests have not been told. Game thread, guest: the host's word.
std::vector<NpcLoot> takeLoot();
void applyLoot(const NpcLoot& loot);
// Game thread (host): someone joined, so everything is told again.
void playerJoined();
// Game thread (host): a guest is past a loading screen (CatchUp). Everything around the
// players is told again now, and once more a few seconds later (by then the guest's
// character stands where it went in our game too).
void catchUp(int player);
// Game thread, every frame: changes waiting for their container to load here, and the
// host's look at the containers around the players.
void onFrame();
// Host, game thread: one of its actors (our reference id) died just now; what its body holds
// is told to the others within half a second.
void noteDeath(std::uint32_t id);
// For workshop.h (settlement building). Game thread.
// What a container holds, summed per item record. False when it isn't loaded or has no list.
bool sums(std::uint32_t container, std::map<std::uint32_t, std::int32_t>& out);
// Our own game put `count` of `item` into a container of the world (below zero: took it
// out) by other means than our character's hands (scrapping, building): told like a take.
void reportOwn(std::uint32_t container, std::uint32_t item, std::int32_t count);
// For trade.h (items changing hands between players). Game thread.
// A weapon's or armour's own parts (OMOD records, sorted) in one stack of an inventory.
std::vector<std::uint32_t> partsOf(RE::TESBoundObject* obj, RE::BGSInventoryItem::Stack* st);
// Adds one `obj` built with exactly these parts to `ref`'s inventory. How many parts went
// on; below zero (and nothing added) when the game functions for parts are unknown.
int addWithParts(RE::TESObjectREFR* ref, RE::TESBoundObject* obj, const std::vector<std::uint32_t>& mods);
// Goes up whenever our character's hands or another player's word changed any container.
std::uint64_t activity();
// The session is over (game thread).
void clear();

}  // namespace wp::plugin::containers
