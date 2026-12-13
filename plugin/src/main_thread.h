#pragma once
// Work that must run on the game's main thread. Queued from any thread, drained
// once per frame from a hook on PlayerCharacter::Update, which only runs while the
// game is unpaused and the player is loaded.
#include <functional>

namespace wp::plugin::main_thread {

void install();                          // call once from F4SE_PLUGIN_LOAD
void post(std::function<void()> work);   // thread-safe

}  // namespace wp::plugin::main_thread
