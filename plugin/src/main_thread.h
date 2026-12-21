#pragma once
// Work that must run on the game's main thread. Queued from any thread, drained
// once per frame from a hook on PlayerCharacter::Update, which only runs while the
// game is unpaused and the player is loaded.
#include <functional>

namespace wp::plugin::main_thread {

void install();                          // call once from F4SE_PLUGIN_LOAD
// thread-safe. While the game is paused (the Pip-Boy, a loading screen) work piles up;
// past 4096 waiting jobs the oldest `post` ones are dropped: they are snapshots (where
// actors stand, objects move) that newer ones replace.
void post(std::function<void()> work);
// thread-safe. Like post(), but never dropped however long the game is paused: something
// that happened once (a quest stage, a collectible, a container, a door...) and is not
// told again. Runs in order with post() work. (Dec 21 test: the guest played Atomic
// Command in a paused Pip-Boy for 50 s; the host's Preston stages were dropped with the
// snapshots, so the guest could still talk to Preston.)
void postKeep(std::function<void()> work);
void everyFrame(std::function<void()> work);  // runs every frame after posted work; startup only
// The time step the game gave the player's update this frame, in game seconds (game thread).
float frameDelta();
// Counts the frames this hook ran (game thread): two reads with the same number saw the
// same moment of the game.
unsigned long long frameNumber();

}  // namespace wp::plugin::main_thread
