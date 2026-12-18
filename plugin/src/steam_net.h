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

// "+connect_lobby <id>" on the command line (the game was started from an invite):
// joins that lobby once the player is in game. Call once at startup.
void checkCommandLine();

}  // namespace wp::plugin::steam
