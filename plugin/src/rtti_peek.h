#pragma once
// Asks the game's own type information what class a vtable belongs to, so a hook can
// check what it is about to patch without trusting header ids or offsets. A bad pointer
// ends the read (the function returns false), never the game.
#include <cstddef>
#include <cstdint>

namespace wp::plugin::rtti {

// Where Fallout4.exe is loaded.
std::uintptr_t imageBase();
// True when `address` lies inside Fallout4.exe's loaded image.
bool inGameImage(std::uintptr_t address);
// Copies the decorated class name of `vtable` (".?AVActor@@") into `out`. `offset`
// receives where this vtable's part sits inside the whole object (0x48 for an actor's
// animation-graph holder).
bool className(std::uintptr_t vtable, char* out, std::size_t size, std::uint32_t* offset = nullptr);
// Copies `size` bytes from `from` to `to`. A bad address ends the copy (false), never the game.
bool copyBytes(const void* from, void* to, std::size_t size);

}  // namespace wp::plugin::rtti
