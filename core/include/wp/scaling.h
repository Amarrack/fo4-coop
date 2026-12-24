#pragma once
// Enemies get tougher for each extra player near the fight, the way Diablo does it:
// mostly more health, a little more damage, and more legendary enemies.
//
//   players near | enemy health | enemy damage | legendary chance     (Normal)
//        1       |    100%      |    100%      |   as the game has it
//        2       |    160%      |    110%      |   +25%
//        3       |    220%      |    120%      |   +50%
//        4       |    280%      |    130%      |   +75%
//
// Hard adds 80% health and 15% damage for each extra player.
//
// Nothing is changed on the enemies themselves. "More health" is done in the damage step:
// a player's hit takes off 1/health-factor of what the game worked out, in that player's
// own game, so health bars (which show a share of full health) go down slower on every
// screen. An enemy's hit on a player is multiplied by the damage factor. The host decides
// the rules and sends them (PartyScaling); every game counts the players near a fight from
// the positions it already has, so all of them come to the same numbers.
//
// Game-agnostic: positions are game units (70 to a meter).
#include <algorithm>
#include <cstdint>
#include <span>

#include "wp/types.h"

namespace wp::scaling {

inline constexpr float kUnitsPerMeter = 70.f;

enum class Mode : std::uint8_t { Off = 0, Normal = 1, Hard = 2 };

// What each extra player adds, in percent, and how near a player has to be to count.
struct Rules {
    std::uint16_t healthStep = 0;     // 60 = +60% enemy health per extra player
    std::uint16_t damageStep = 0;     // 10 = +10% enemy damage per extra player
    std::uint16_t legendaryStep = 0;  // 25 = +25% legendary chance per extra player
    std::uint16_t rangeMeters = 0;    // players within this of the fight count
    bool          operator==(const Rules&) const = default;
    bool          on() const { return rangeMeters > 0 && (healthStep || damageStep || legendaryStep); }
};

inline constexpr std::uint16_t kMaxStep = 500;    // a host can't ask for more than +500% a player
inline constexpr std::uint16_t kMaxRange = 2000;  // meters
inline constexpr int           kMaxCounted = 8;

inline constexpr Rules rulesFor(Mode m) {
    switch (m) {
        case Mode::Normal: return {60, 10, 25, 115};  // 115 m: the 8000 units of the design
        case Mode::Hard: return {80, 15, 25, 115};
        default: return {};
    }
}

// What arrives from another PC is held to sane numbers.
inline constexpr Rules clamped(Rules r) {
    r.healthStep = (std::min)(r.healthStep, kMaxStep);
    r.damageStep = (std::min)(r.damageStep, kMaxStep);
    r.legendaryStep = (std::min)(r.legendaryStep, kMaxStep);
    r.rangeMeters = (std::min)(r.rangeMeters, kMaxRange);
    return r;
}

// How many of the party stand within the rules' range of this place. Never under 1: a
// fight always has the one who is in it.
inline int playersNear(const Rules& r, Vec3 place, std::span<const Vec3> party) {
    const float range = static_cast<float>(r.rangeMeters) * kUnitsPerMeter;
    int n = 0;
    for (const Vec3& p : party) {
        const Vec3 d = p - place;
        if (d.x * d.x + d.y * d.y + d.z * d.z <= range * range) ++n;
    }
    return std::clamp(n, 1, kMaxCounted);
}

inline float factor(std::uint16_t step, int players) {
    return 1.f + static_cast<float>(step) / 100.f * static_cast<float>(std::clamp(players, 1, kMaxCounted) - 1);
}
// An enemy has this many times its health with `players` near.
inline float healthFactor(const Rules& r, int players) { return r.on() ? factor(r.healthStep, players) : 1.f; }
// An enemy's hit on a player does this many times its damage.
inline float damageFactor(const Rules& r, int players) { return r.on() ? factor(r.damageStep, players) : 1.f; }
// A legendary enemy is this many times as likely.
inline float legendaryFactor(const Rules& r, int players) { return r.on() ? factor(r.legendaryStep, players) : 1.f; }
// The share of a player's hit on an enemy that stays off: the rest is given back.
inline float keptShare(const Rules& r, int players) { return 1.f / healthFactor(r, players); }

}  // namespace wp::scaling
