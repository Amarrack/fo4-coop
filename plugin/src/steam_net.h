#pragma once
// Steam lobbies, invites and Valve's relay network, through the game's own
// steam_api64.dll (looked up at runtime, never linked).
//
// Hosting creates a friends-only lobby that friends can join from the Steam
// overlay or their friends list ("Join Game"); accepting an invite joins the
// lobby and connects to its owner over Steam's relay (no port forwarding).
// The session itself is the same as over direct IP: only the transport differs.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "wp/transport.h"

namespace wp::plugin::steam {

// Loads every Steam function this uses. False if the DLL or any function is missing
// (GOG, Game Pass, an old SDK): co-op then offers direct IP only.
bool netInit();
bool netAvailable();

// Runs Steam callbacks (invites, lobby events). Game thread, every frame.
void pump();

// Messages over Steam's relay. Addresses are "steam:<SteamID64>".
// Only one may exist at a time: it owns the session-request callbacks.
std::unique_ptr<ITransport> makeSteamTransport();
inline constexpr const char* kAddressPrefix = "steam:";

// Lobby. Game thread.
void hostLobby(int maxMembers);  // friends-only; invites work once it exists
void leaveLobby();
bool inLobby();
bool openInviteDialog();         // the Steam overlay's invite window; false if no lobby yet

// Called on the game thread when this player accepted an invite (or Join Game) and
// entered someone's lobby: connect to that host. `hostAddress` is "steam:<id>".
void setJoinHandler(std::function<void(const std::string& hostAddress, const std::string& hostName)> handler);
// Called on the game thread instead when that lobby's host runs another version of the
// mod (its protocol number differs from ours): no connection is tried.
void setJoinRefusedHandler(std::function<void(const std::string& hostName, int theirProtocol)> handler);

// Friends who are in a Steam lobby of this game right now: what the Join Game screen on the
// main menu lists. Any thread; asks Steam for a lobby's details the first time it is seen,
// so `known` turns true a moment later.
struct HostingFriend {
    std::uint64_t id = 0;        // the friend's SteamID64
    std::uint64_t lobby = 0;
    std::string   name;
    bool          known = false; // the lobby's details have arrived
    bool          ours = false;  // a WastelandParty lobby (wp_game)
    int           protocol = 0;  // the host's protocol number (0 = not said)
    int           players = 0, maxPlayers = 0;
};
std::vector<HostingFriend> hostingFriends();
bool canListFriends();           // false: this Steam can't tell (the screen says so)

// Enters that lobby as if its invite had been accepted: the join handler is then called.
// Game thread.
void joinLobby(std::uint64_t lobby);

// Called on the game thread when Steam did not let this player into a lobby they asked
// for (full, closed meanwhile, ...). `response` is Steam's EChatRoomEnterResponse.
void setJoinFailedHandler(std::function<void(int response)> handler);

// "+connect_lobby <id>" on the command line (the game was started from an invite):
// joins that lobby once the player is in game. Call once at startup.
void checkCommandLine();

}  // namespace wp::plugin::steam
