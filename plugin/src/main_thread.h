#pragma once
// Work that must run on the game's main thread. Queued from any thread, drained
// once per frame from a hook on PlayerCharacter::Update, which only runs while the
// game is unpaused and the player is loaded.
#include <functional>

namespace wp::plugin::main_thread {

void install();                          // call once from F4SE_PLUGIN_LOAD
void post(std::function<void()> work);   // thread-safe
void everyFrame(std::function<void()> work);  // runs every frame after posted work; startup only
// The time step the game gave the player's update this frame, in game seconds (game thread).
float frameDelta();
// Counts the frames this hook ran (game thread): two reads with the same number saw the
// same moment of the game.
unsigned long long frameNumber();

}  // namespace wp::plugin::main_thread
