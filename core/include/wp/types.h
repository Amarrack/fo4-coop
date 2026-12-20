#pragma once
// Plain data types shared by every layer. Nothing here knows about Fallout 4.
#include <array>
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
inline constexpr int      kTickRate      = 60;   // session ticks (and snapshots of a moving actor) per second
inline constexpr int      kMaxAnimFloats = 48;    // animation graph values (floats and whole numbers) carried per snapshot

struct Vec3 {
    float x = 0, y = 0, z = 0;
    bool operator==(const Vec3&) const = default;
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
    std::uint16_t locomotion = 0;  // coarse locomotion state (0 idle, 1 walk, 2 run, 3 sprint)
    std::uint8_t  flags = 0;       // see ActorFlags
    float         health = 1.0f;   // 0..1 fraction
    // Animation graph variables, in the order the session agreed on (e.g. Speed, Direction).
    std::uint8_t  animCount = 0;
    std::array<float, kMaxAnimFloats> anim{};
    // Bit i set: anim[i] is a whole number (a state id, a mode). It is sent exactly and
    // never blended between two samples.
    std::uint64_t animStepped = 0;
    std::uint32_t animBools = 0;   // up to 32 graph bools, same agreement
    // The furniture the actor is using on its owner's PC (a workbench, a cooking or chem
    // station, a chair, a bed): that reference's id there, and the record it is placed
    // from, so a PC whose copy of it has another id (one built in a settlement) can find
    // its own by record and place. 0 = none.
    std::uint32_t furniture = 0;
    std::uint32_t furnitureBase = 0;
};

namespace ActorFlags {
inline constexpr std::uint8_t kSneaking     = 1 << 0;
inline constexpr std::uint8_t kWeaponDrawn  = 1 << 1;
inline constexpr std::uint8_t kPowerArmor   = 1 << 2;
inline constexpr std::uint8_t kTeleported   = 1 << 3;  // don't blend from the previous position
inline constexpr std::uint8_t kInMenu       = 1 << 4;
inline constexpr std::uint8_t kDowned       = 1 << 5;
inline constexpr std::uint8_t kDead         = 1 << 6;  // NPCs: dead on its owner's machine
// NPCs: one of the host's companions (Dogmeat, a follower). Guests can't talk to it or
// command it. Shares its bit with kInMenu, which only players use.
inline constexpr std::uint8_t kCompanion    = 1 << 4;
inline constexpr std::uint8_t kPartyKill    = 1 << 7;  // NPCs, with kDead: a player of the party killed it
}  // namespace ActorFlags

}  // namespace wp
