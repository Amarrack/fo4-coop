#pragma once
// Plain data types shared by every layer. Nothing here knows about Fallout 4.
#include <cstdint>

namespace wp {

using NetId    = std::uint32_t;  // session-wide id of a replicated object
using PlayerId = std::uint8_t;   // 0 = host, 1..3 = guests
using ConnId   = std::uint32_t;  // transport-level connection handle
using Tick     = std::uint32_t;  // simulation tick (host clock)

inline constexpr PlayerId kHostPlayer    = 0;
inline constexpr PlayerId kNoPlayer      = 0xFF;
inline constexpr NetId    kInvalidNetId  = 0;
inline constexpr int      kMaxPlayers    = 4;
inline constexpr int      kTickRate      = 30;   // snapshots per second

struct Vec3 {
    float x = 0, y = 0, z = 0;
};

inline Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }

// One moment of an actor's movement state: what the owner sends every tick.
struct ActorState {
    NetId         id    = kInvalidNetId;
    Tick          tick  = 0;
    Vec3          pos;
    Vec3          vel;
    float         yaw   = 0;       // radians, 0..2pi
    std::uint16_t anim  = 0;       // animation/locomotion state index
    std::uint8_t  flags = 0;       // bit0 sneaking, bit1 weapon drawn, bit2 in power armor
    float         health = 1.0f;   // 0..1 fraction
};

}  // namespace wp
