#pragma once
// Every shot a player fires is seen by the others: the flash at the muzzle, the bang, the
// tracer and the mark where it lands.
//
// What was there before: a player's attack animation is replayed on their stand-in, and
// the game then fires the stand-in's own gun, with its own flash, sound, tracer and bullet
// hole (the bullet's damage is taken off: shots.h). Two gaps showed in the logs:
//  - Not every shot came out. Dec 20 test: the host fired 40 times, his stand-in in the
//    friend's game 28 times; the friend fired 24 times, his stand-in 9 times. The
//    animation is refused while the stand-in is busy with the last one.
//  - Each copy flies along the stand-in's own aim, so its bullet hole is near the real
//    one, not on it.
//
// What this file adds (the wire message is Shots, which the session side has carried
// since the smoothness work; nothing sent it until now):
//  - The shooter's game tells every projectile its own character launches (where from,
//    which way, weapon, ammo) and where each lands (point, surface, what was hit).
//  - A stand-in's own shot is paired with the next told shot of its player and turned
//    onto that shot's line (INI standin_shot_aim).
//  - A told shot the stand-in did not fire within a moment is fired for it through the
//    game's own "fire this weapon from this reference" task, the one the game's scripts
//    use (INI standin_shot_fill). It is a stand-in's shot like any other: no damage.
//    One fill covers a whole volley (a shotgun's pellets come as several shots).
//  - A told landing that no copy of ours reproduced gets the weapon's own impact effect
//    played towards that point (INI shot_impact_fill), and if the game would not fire
//    for the stand-in at all, the weapon's own shot sound is played at the stand-in.
//
// Damage is not touched: what a shot does is still its shooter's game's word.
//
// INI sync_shots. Log lines start "shot sync:"; every 30 s a line says how many told
// shots were paired, filled or left out, and how far our copies landed from the real
// landings on average.
//
// Unproven in game: that turning the projectile after its set-up changes where it flies
// (the landing distance in the log says), that the fire task shows a muzzle flash, and
// that the script call for the impact effect is taken.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace RE {
class Actor;
}

namespace wp::plugin::shot_sync {

void configure(const Settings& s);  // any thread
bool enabled();                     // any thread

// ---- from the projectile hooks (any thread) ----
// Our own character launched a projectile (not a grenade or mine: throwables.h).
void ownLaunched(std::uint32_t ref, std::uint32_t projectile, std::uint32_t weapon, std::uint32_t ammo, const float pos[3],
                 const float angle[3]);
// It landed. `index`: which landing of that projectile (a bullet can go through things).
void ownImpact(std::uint32_t ref, const float point[3], const float normal[3], std::uint32_t collidee);
// A stand-in's own projectile was set up. Returns the angles (around x and z, radians) to
// turn it to, when its player's shot is known already.
struct Aim {
    float x = 0.f, z = 0.f;
};
std::optional<Aim> standInLaunched(std::uint32_t shooterHandle, std::uint32_t ref);
void standInImpact(std::uint32_t ref, const float point[3]);

// ---- session thread ----
// What there is to tell about our own shots since the last call. The session numbers the
// shots when it sends them; `sent` must be called with them afterwards so the landings
// can name their shot.
void take(NetId ownAvatar, std::vector<Shot>& shots);
void sent(const std::vector<Shot>& shots);
std::vector<ShotImpact> takeImpacts(NetId ownAvatar);

// ---- game thread ----
// Other players' shots and landings.
void apply(const std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts);
// Every frame: the stand-ins in our game now (their avatar, their actor).
struct StandIn {
    NetId         avatar = kInvalidNetId;
    RE::Actor*    actor = nullptr;
    std::uint32_t handle = 0;
};
void setStandIns(const std::vector<StandIn>& standIns);
void onFrame();
void clear();
std::vector<std::string> debugLines();  // any thread

}  // namespace wp::plugin::shot_sync
