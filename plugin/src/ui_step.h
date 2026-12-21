#pragma once
// The menus' own step, moved behind the world's step while a menu keeps the world running.
//
// Read from Fallout4.exe 1.11.240 (Dec 21), and the same shape as the old-gen game that
// the mod Fallsouls (kassent, source on GitHub) patches:
//
//  - Each frame the game's main function (id 2228917) asks "does the world run this
//    frame?". If it does, it starts a helper thread (id 2227537 sets its state to 1), goes
//    on with the world and the picture, and at the end waits for the helper (id 2227538).
//    One of the helper's jobs is the "UI task" (id 2227547): hand the frame's key and mouse
//    events to the menus, update the Pip-Boy, run the UI's messages and advance the menus'
//    Flash movies. So with the world running, the menus run on that helper thread at the
//    same time as the world.
//  - If the world is paused, no helper runs and the main thread does the same UI work
//    itself, after its own part of the frame.
//  - The Pip-Boy is written for the second case only. Its "may my movie advance?"
//    (PipboyMenu vtable slot 13) and its "do I take this input?" (its input vtable slot 1)
//    both say no while the helper's state is 1 (id 2227535 with argument 1). That is why a
//    Pip-Boy created without "pauses game" opened empty (Dec 20), and why one unpaused after
//    opening took no keys at all (Dec 21: "refused otherwise" for every button).
//
// What this module does, at plugin load: the UI task is replaced by ours. Ours does what
// the game's does, except that while setDeferred(true) holds it only notes that the UI
// work is owed. A second hook, on the main thread right after it has waited for the helper
// (the call at main function + 0xD1B, where the paused game does its UI work), then does
// the owed work. The helper's state is 0 again by then, so the Pip-Boy advances and takes
// input exactly as in a paused game, while the world has already run its step.
//
// Nothing changes while setDeferred is false: the UI task does the game's own work on the
// game's own thread. Both hooks check the bytes they replace first and are left out on any
// other game version; ready() says whether they are in.
#include <cstdint>

namespace wp::plugin::ui_step {

// Plugin load, before the game runs. enabled = false leaves the game untouched.
void install(bool enabled, std::uint32_t gameVersionPacked);
bool ready();                 // any thread: both hooks are in
void setDeferred(bool on);    // any thread: the menus run on the main thread, after the world
bool deferred();              // any thread
bool helperRunning();         // any thread: the game's helper thread is in its world step now

struct Counts {
    std::uint64_t onHelper = 0;   // UI steps done on the helper thread, as in the game
    std::uint64_t afterWorld = 0; // UI steps done on the main thread after the world's step
};
Counts counts();              // any thread

}  // namespace wp::plugin::ui_step
