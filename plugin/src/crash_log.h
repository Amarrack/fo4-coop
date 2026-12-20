#pragma once
#include <cstdint>
#include <string>

// Writes a short crash report into WastelandParty.log when the game crashes: where it
// crashed (module + offset, Address Library id for Fallout4.exe, function and line for
// our own DLL when its .pdb sits next to it), the registers and the probable call stack.
namespace wp::plugin::crash_log {

// Safe to call more than once: it re-installs itself if something replaced it.
void install();
// small (default), full or off: the minidump written next to the logs on a crash.
void setDumpMode(const std::string& mode);
// Whether the installed Address Library has this id for the running game. The library's
// own lookup does not check, so a game function that was never called before is asked
// about here first.
bool knowsId(std::uint64_t id);
// The player is closing the game (the exit save was written, or the window was closed).
// The game often throws an error on its own way out; within half a minute of this it is
// logged as a short "EXIT" note instead of a crash report, and no dump file is written.
// Any thread.
void noteClosing(const char* why);
// A minidump of the running game (hang-*.dmp next to the logs) when something seems stuck,
// e.g. a loading screen that never ends; every thread's stack is in it. Any thread.
bool writeHangDump(const char* why);

}  // namespace wp::plugin::crash_log
