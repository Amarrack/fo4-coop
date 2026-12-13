#pragma once
// Finds out what the game's own steam_api64.dll can do, without linking to it.
// Steam lobbies, invites and the relay all depend on the SDK version Bethesda
// shipped, so the plugin asks at runtime and logs the answer.
#include <string>
#include <vector>

namespace wp::plugin::steam {

struct Info {
    bool        loaded = false;      // steam_api64.dll is in the process
    std::string dllVersion;          // file version, if readable
    bool        friends = false;     // persona name, invite dialog
    bool        lobbies = false;     // ISteamMatchmaking lobby calls
    bool        relay = false;       // ISteamNetworkingSockets P2P over Valve's relay
    std::string personaName;         // the player's Steam name, if available
    std::vector<std::string> found;  // export names, for the log and the Co-op window
    std::vector<std::string> missing;
};

const Info& probe();   // runs once, then cached; call from the game thread first

}  // namespace wp::plugin::steam
