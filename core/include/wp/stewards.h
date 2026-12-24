#pragma once
// Whose game runs the NPCs around each player.
//
// The host's game runs the world, but only the part of it the host's game has loaded: the
// surroundings of the host's own character. A guest who goes somewhere else stands in a
// part of the world that only its own game has loaded. Someone's game has to run the
// actors there, and when two guests are there together it has to be the same game for
// both, or each fights its own copy of every raider.
//
// The rule: players who stand together share one world. "Together" is the same area (the
// same interior, or the same worldspace) and close enough that their games have the same
// surroundings loaded; it chains, so A near B and B near C makes one group of three. A
// group with the host in it is run by the host's game. Any other group is run by the game
// of its lowest player number (who has been in the session longest): its steward.
//
// Two players drifting around the edge of the range must not hand the world back and forth
// every second, so a pair that was together stays together until it is clearly apart
// (`splitUnits`), and a pair that was apart only joins once it is clearly close
// (`joinUnits`).
#include <cstdint>
#include <vector>

#include "wp/messages.h"
#include "wp/types.h"

namespace wp::stewards {

struct Where {
    PlayerId      player = kNoPlayer;
    std::uint32_t area = 0;      // PlayerArea::area; 0 = not known
    Vec3          pos;
    bool          hasPos = false;  // false: nothing heard of its position yet
};

struct Rules {
    float joinUnits = 9000.f;    // about 128 m: closer than this, two players are together
    float splitUnits = 12000.f;  // about 171 m: further than this, they are apart
    PlayerId host = kHostPlayer; // which player hosts: not player 0 after a handover
};

// Who runs the world around each player of `players`. `before`: the answer of the last
// call (for the pairs near the edge); empty the first time. A player whose area is not
// known, or whose position is not, is alone (and its own steward) unless it is the host.
// The answer is sorted by player.
std::vector<Steward> elect(const std::vector<Where>& players, const std::vector<Steward>& before, const Rules& rules = {});

// The steward of `player` in `who`; kHostPlayer when it is not listed.
PlayerId stewardOf(const std::vector<Steward>& who, PlayerId player);

}  // namespace wp::stewards
