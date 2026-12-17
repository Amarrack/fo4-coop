#pragma once
// Dying in co-op: downed, revive, party wipe (design doc "Co-op gameplay rules").
//
// In a session a player's character can't die (world_sync.h makes it "essential", the
// game's own rule for companions). When it runs out of health it goes down and STAYS
// down (the game's "no bleedout recovery" switch), and:
//
//  - A partner who stands next to it and presses the revive key (INI revive_key, H) uses
//    one of their own stimpaks on it: it gets up with part of its health (revive_health).
//    The same key on a partner who is up and hurt heals them with a stimpak.
//  - When every player is down at the same time, the host picks the nearest settlement
//    its player owns (Sanctuary when none) and the whole party stands up there, each
//    leaving part of their caps (wipe_caps, percent) where they fell. Nothing is
//    reloaded, the world carries on.
//  - A downed player who doesn't want to wait holds the key (give_up_seconds) and goes to
//    the settlement alone, paying the same caps.
//
// The host can go down like anyone. Who is down is decided per player by that player's
// own game and told to the host; the host's session keeps the list and decides stimpaks
// and wipes (core: HostSession::setLife / useStimpak / respawn).
//
// Game thread unless a function says otherwise.
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin::party_life {

void configure(const Settings& s);
bool enabled();   // any thread

// What the session should send for us. Filled on the game thread, taken by the session's
// thread every tick.
struct Outbox {
    std::optional<bool>   life;       // our character went down (true) / is up again by itself (false)
    std::vector<PlayerId> stimpaks;   // use one of our stimpaks on these players
    bool                  giveUp = false;
    // Host: the place picked for a respawn (player kNoPlayer = the whole party).
    std::vector<std::pair<PlayerId, std::uint32_t>> respawns;
    bool empty() const { return !life && stimpaks.empty() && !giveUp && respawns.empty(); }
};
Outbox take();   // any thread

struct Partner {
    PlayerId    id = kNoPlayer;
    NetId       avatar = kInvalidNetId;
    std::string name;
};
// Several times a second while in a session: watches our own character, the key, and
// runs whatever is in progress (getting up, the trip to the settlement).
void update(PlayerId we, bool host, const std::vector<Partner>& partners);

// From the session.
void onLife(const PlayerLife& life);          // another player went down / is up again
void onStimpak(const StimpakUsed& used);      // anyone used a stimpak on anyone
void onRespawn(const PartyRespawn& respawn);  // someone, or everyone, goes to a settlement
void onWipe();                                // host: every player is down
void onGiveUp(PlayerId player);               // host: that guest gives up waiting
void sessionEnded();
void afterLoad();                             // a save was loaded

bool isDown();              // any thread: our own character
bool busy();                // any thread: our character is down, getting up or on its way to a settlement
bool isDown(PlayerId id);   // any thread: another player, as the host told us

// Text for the middle of the screen (any thread); both empty = nothing to show.
struct Banner {
    std::string title, line;
};
Banner banner();

std::vector<std::string> debugLines();   // any thread

}  // namespace wp::plugin::party_life
