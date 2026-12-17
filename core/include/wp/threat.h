#pragma once
// Who enemies attack (design doc, "Who enemies attack: threat rules"). The host decides.
//
// Every enemy in a fight with the party keeps a threat number per player. Each round the
// host tells this what every enemy sees (distance, line of sight, sneaking, downed) and
// what damage it took from whom, and gets back the player each enemy should attack.
//
// The nine rules, and how they are resolved against each other:
//  1. Threat score: damage counts most, then closeness, then being in sight.
//  2. A player out of sight for about 3 s is lost: its threat fades fast and the enemy
//     turns to someone it can see.
//  3. Stickiness: an enemy only switches when the other player's threat is 30% higher.
//  4. Taunt: one hard hit makes the enemy turn on the attacker at once. A taunt beats the
//     stickiness rule.
//  5. Stealth: a sneaking player builds threat slowly, and a hit from a sneaking player
//     the enemy is not already fighting is not a taunt (stealth wins over taunt).
//  6. Downed players are ignored unless nobody else is left.
//  7. Spread: no more than 60% of the enemies go for the same player, applied after the
//     ranking (the enemies that preferred that player least move to their second choice).
//  8. A player further than about 50 m is dropped, with its threat.
//  9. Damage by a player's helpers (companion, turret) counts for that player, in part.
//
// Game-agnostic: ids are whatever the caller uses (reference id for an enemy, avatar id
// for a player), distances are meters, time is seconds.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace wp::threat {

using EnemyId  = std::uint32_t;
using PlayerId = std::uint32_t;  // 0 = nobody

struct Rules {
    float damageScale   = 100.f;  // threat for damage equal to the enemy's full health
    float closePerSec   = 2.f;    // threat per second at arm's length, falling to 0 at dropRange
    float sightPerSec   = 1.f;    // threat per second while the enemy sees the player
    float fadePerSec    = 0.05f;  // share of all threat that fades each second
    float lostSightSec  = 3.f;    // rule 2
    float stickiness    = 0.30f;  // rule 3
    float tauntHit      = 0.25f;  // rule 4: one hit of this share of the enemy's full health
    float tauntSec      = 4.f;    //         holds the enemy on the attacker this long
    float stealthFactor = 0.25f;  // rule 5: share of the usual threat a sneaking player builds
    float spreadCap     = 0.60f;  // rule 7
    float dropRange     = 50.f;   // rule 8, meters
    float helperShare   = 0.50f;  // rule 9
};

// One player as one enemy has it this round.
struct PlayerView {
    PlayerId player = 0;
    float    distance = 0.f;   // meters
    bool     seen = true;      // line of sight; true when it is not known
    bool     sneaking = false;
    bool     downed = false;
};

enum class Reason : std::uint8_t {
    None,        // no player to attack
    Keep,        // same target as before
    First,       // it had no target of ours yet
    Higher,      // another player's threat is higher by more than the stickiness
    Taunt,       // a hard hit
    LostSight,   // its target has been out of sight too long
    TooFar,      // its target is beyond the drop range
    Downed,      // its target went down and someone else is up
    Gone,        // its target left
    Spread,      // too many enemies were on its target
    OnlyOne,     // nobody valid, so the best of the rest (unseen or downed)
};
const char* toString(Reason r);

struct Order {
    EnemyId  enemy = 0;
    PlayerId target = 0;       // 0 = leave it to the game
    PlayerId previous = 0;     // what we had decided the round before
    Reason   reason = Reason::None;
    bool     changed = false;  // target differs from the round before
    float    threat = 0.f;     // of the target
    float    previousThreat = 0.f;
};

class Director {
public:
    explicit Director(Rules rules = {}) : rules_(rules) {}
    void setRules(const Rules& rules) { rules_ = rules; }
    const Rules& rules() const { return rules_; }

    // A hit on `enemy` by `player`, as a share of the enemy's full health. `helper`: by
    // the player's companion or turret, not the player.
    void damage(EnemyId enemy, PlayerId player, float fraction, bool helper = false);

    // Once per round for each enemy in the fight: who it is attacking in the game right
    // now (0 = nobody we know) and how it stands to each player.
    void observe(EnemyId enemy, PlayerId gameTarget, std::vector<PlayerView> players);

    // Ends the round, `dt` seconds after the last: one order per enemy observed in it.
    // Enemies not observed for 10 s are forgotten.
    std::vector<Order> decide(float dt);

    void forget(EnemyId enemy) { enemies_.erase(enemy); }
    void clear() { enemies_.clear(); }
    float threat(EnemyId enemy, PlayerId player) const;
    std::size_t enemyCount() const { return enemies_.size(); }

private:
    struct Entry {
        float threat = 0.f;
        float unseenFor = 0.f;
        float distance = 0.f;
        bool  seen = true, sneaking = false, downed = false;
        bool  present = false;  // in this round's view
    };
    struct Enemy {
        std::unordered_map<PlayerId, Entry> players;
        PlayerId target = 0;       // our decision
        PlayerId gameTarget = 0;
        PlayerId tauntBy = 0;
        float    tauntLeft = 0.f;
        bool     observed = false;
        float    idle = 0.f;
    };
    bool valid(const Entry& e) const;      // can be attacked by the normal rules
    bool reachable(const Entry& e) const;  // in range at all

    Rules rules_;
    std::unordered_map<EnemyId, Enemy> enemies_;
};

}  // namespace wp::threat
