#pragma once
// Diagnostics for the plugin: categorised, levelled logging, per-session log files,
// a session header that records everything about this PC that matters for a bug
// report, live counters for the F6 Debug tab, and the report bundle.
//
// Log lines look like
//   [2026-12-14 02:10:19.663] [ 1234] [I] [net    ] host: 'Bot' joined as player 1
// in Documents\My Games\Fallout4\F4SE\WastelandParty.log (this run) and in
// Documents\My Games\Fallout4\F4SE\WastelandParty\session-YYYYMMDD-HHMMSS.log (kept
// for the last log_keep runs). The bot writes the same timestamp format.
//
// Levels are set in WastelandParty.ini: log_level for everything, log_<category> for
// one category (for example log_net = trace), and can be changed live in F6 > DEBUG.
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "wp/diagnostics.h"

namespace wp::plugin {
struct Settings;
}

namespace wp::plugin::diag {

enum class Cat : std::uint8_t {
    Core,     // startup, settings, game events
    Net,      // sessions, connections, packets (trace = every packet)
    Steam,    // lobbies, invites, relay
    Spawn,    // placing and removing stand-ins
    Gear,     // equipment on stand-ins
    Looks,    // faces and bodies
    Move,     // stand-in movement (follow, path, teleport)
    Anim,     // animation graph variables, sneak
    Sync,     // drift between where a stand-in is and where its player is
    Papyrus,  // Papyrus calls made by the plugin
    Ui,       // Co-op window, party frames, overlay
    Crash,    // crash reports
    Count
};
inline constexpr std::size_t kCatCount = static_cast<std::size_t>(Cat::Count);

const char* name(Cat c);

namespace detail {
extern std::array<std::atomic<std::uint8_t>, kCatCount> g_levels;
}

inline LogLevel level(Cat c) {
    return static_cast<LogLevel>(detail::g_levels[static_cast<std::size_t>(c)].load(std::memory_order_relaxed));
}
inline bool on(Cat c, LogLevel l) { return l >= level(c) && l != LogLevel::Off; }
void setLevel(Cat c, LogLevel l);

void write(Cat c, LogLevel l, std::string_view text);

// At plugin load: adds the session log file and the in-memory history to the logger,
// removes old session logs, applies the INI's levels and writes the first part of the
// header (build, game, F4SE, Windows, files on disk, INI).
void init(const Settings& s, const REL::Version& runtime, const REL::Version& f4se);
// Levels from the INI (also used when the INI is reloaded).
void applyLevels(const Settings& s);
// When the game's data is loaded: the load order and its hash.
void writeLoadOrder();
void flush();

// The newest log lines (for the Debug tab), oldest first.
std::vector<std::string> recentLines(std::size_t max);

std::filesystem::path logFolder();          // ...\F4SE\WastelandParty
std::filesystem::path sessionLogPath();     // this run's session log
std::filesystem::path mainLogPath();        // ...\F4SE\WastelandParty.log
std::uint64_t loadOrderHash();              // 0 until writeLoadOrder ran
const std::vector<std::string>& loadOrder();

// A short plain-text summary (build, versions, session state, links) for the clipboard.
std::string summaryText();

// debug-latest.txt in the log folder: the Debug tab's whole content (summary, stand-ins,
// load order, the newest log lines), rewritten every 5 s from launch, so nobody has to
// press SAVE REPORT. Started by init(); the file is replaced at each game launch.
// `extra` adds lines from parts diag doesn't know (the stand-ins).
void setLiveExtra(std::function<std::vector<std::string>()> extra);
void writeLiveFile();
// Packs this run's logs, the last session logs, crash dumps, the INI files, plugins.txt
// and a summary into WastelandParty\report-YYYYMMDD-HHMMSS.zip. Returns its path, or an
// empty path and the reason in `error`. Runs file I/O only; call it off the game thread.
std::filesystem::path saveReportBundle(std::string& error);

// Live counters, shown in the Debug tab and written to the log every minute.
struct Counters {
    std::atomic<std::uint64_t> warnings{0}, errors{0};
    std::atomic<std::uint64_t> snaps{0};            // stand-ins teleported to catch up
    std::atomic<std::uint64_t> driftWarnings{0};    // stand-ins too far from their player
    std::atomic<std::uint64_t> papyrusCalls{0};
    std::atomic<std::uint64_t> spawns{0}, despawns{0};
    std::atomic<std::uint64_t> gearApplied{0};
};
Counters& counters();

// Network status the session thread publishes for the Debug tab.
struct NetView {
    std::string             role;       // host / guest / off
    std::string             state;
    std::uint32_t           tick = 0;
    std::vector<LinkStats>  links;
    std::vector<std::string> players;   // "1 Bot (avatar 2)"
};
void publishNet(NetView v);
NetView netView();

}  // namespace wp::plugin::diag

// Usage: LOG_I(Net, "host: {} joined", name). The text is only formatted when the
// category's level lets the line through, so trace lines cost nothing when off.
#define WP_LOG(cat, lvl, ...)                                                                        \
    do {                                                                                             \
        if (::wp::plugin::diag::on(::wp::plugin::diag::Cat::cat, ::wp::LogLevel::lvl))               \
            ::wp::plugin::diag::write(::wp::plugin::diag::Cat::cat, ::wp::LogLevel::lvl,             \
                                      std::format(__VA_ARGS__));                                     \
    } while (0)
#define LOG_T(cat, ...) WP_LOG(cat, Trace, __VA_ARGS__)
#define LOG_D(cat, ...) WP_LOG(cat, Debug, __VA_ARGS__)
#define LOG_I(cat, ...) WP_LOG(cat, Info, __VA_ARGS__)
#define LOG_W(cat, ...) WP_LOG(cat, Warn, __VA_ARGS__)
#define LOG_E(cat, ...) WP_LOG(cat, Error, __VA_ARGS__)
