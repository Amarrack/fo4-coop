#pragma once

// Writes a short crash report into WastelandParty.log when the game crashes: where it
// crashed (module + offset, Address Library id for Fallout4.exe, function and line for
// our own DLL when its .pdb sits next to it), the registers and the probable call stack.
namespace wp::plugin::crash_log {

// Safe to call more than once: it re-installs itself if something replaced it.
void install();

}  // namespace wp::plugin::crash_log
