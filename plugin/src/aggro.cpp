#include "aggro.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <iterator>
#include <mutex>
#include <unordered_map>

#include "crash_log.h"
#include "main_thread.h"
#include "rtti_peek.h"
#include "puppets.h"
#include "wp/threat.h"

namespace wp::plugin::aggro {
namespace {

using clock = std::chrono::steady_clock;
constexpr float kUnitsPerMeter = 70.f;

std::atomic<bool> g_on{true};
std::atomic<bool> g_order{true};
std::atomic<bool> g_sight{true};
std::mutex        g_rulesMtx;
threat::Rules     g_rules;       // under g_rulesMtx
bool              g_rulesNew = false;

threat::Director g_director;
clock::time_point g_lastAt{};
clock::time_point g_summaryAt{};
clock::time_point g_ownAttackAt{};
// Enemies the game has attacking each party member, from the last look, and when that was.
std::unordered_map<NetId, int> g_enemiesOn;
clock::time_point g_enemiesOnAt{};

struct Enemy {
    std::string       name;
    float             lastHealth = -1.f;
    float             guestDamage = 0.f;   // known hits by guests since the last look
    NetId             gameTarget = kInvalidNetId;
    clock::time_point partyTargetAt{};     // when the game last had it on one of us
    clock::time_point orderAt{};
    NetId             ordered = kInvalidNetId;
    int               orders = 0, repeats = 0, logs = 0;
    bool              refusedLogged = false;
};
std::unordered_map<std::uint32_t, Enemy> g_enemies;  // by reference id

// Line of sight, asked from the game: (enemy, player) -> last answer.
struct Sight {
    bool              sees = true;
    clock::time_point answeredAt{};
    clock::time_point askedAt{};
};
std::unordered_map<std::uint64_t, Sight> g_sightCache;
std::uint64_t g_sightAsked = 0, g_sightAnswered = 0, g_sightUnseen = 0, g_sightRefused = 0, g_sightNoAnswer = 0;
std::uint64_t g_ordersSent = 0, g_ordersRefused = 0;

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;

std::uint64_t pairKey(std::uint32_t enemy, NetId player) { return (static_cast<std::uint64_t>(enemy) << 32) | player; }

bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor->GetNPC();
    if (!npc) return "?";
    const auto name = RE::TESFullName::GetFullName(*npc);
    return name.empty() ? std::format("unnamed, record {:08X}", npc->GetFormID()) : std::format("{}", name);
}

struct Member {
    NetId      id = kInvalidNetId;
    RE::Actor* actor = nullptr;
    bool       sneaking = false, downed = false;
    std::string label;
};

std::string label(const std::vector<Member>& party, NetId id) {
    for (const auto& m : party)
        if (m.id == id) return m.label;
    return id ? std::format("player {}", id) : std::string("nobody of the party");
}

void onSight(std::uint32_t enemy, NetId player, bool answered, bool sees) {
    if (!answered) {
        ++g_sightNoAnswer;
        return;
    }
    ++g_sightAnswered;
    if (!sees) ++g_sightUnseen;
    auto& s = g_sightCache[pairKey(enemy, player)];
    s.sees = sees;
    s.answeredAt = clock::now();
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.aggroRules;
    g_order = s.aggroOrder;
    g_sight = s.aggroSight;
    threat::Rules r;
    r.stickiness = std::clamp(s.aggroStick, 0.f, 500.f) / 100.f;
    r.spreadCap = std::clamp(s.aggroSpread, 10.f, 100.f) / 100.f;
    r.dropRange = std::clamp(s.aggroRange, 5.f, 500.f);
    r.lostSightSec = std::clamp(s.aggroLostSight, 0.5f, 60.f);
    r.tauntHit = std::clamp(s.aggroTauntHit, 1.f, 100.f) / 100.f;
    r.tauntSec = std::clamp(s.aggroTauntTime, 0.f, 60.f);
    r.stealthFactor = std::clamp(s.aggroStealth, 0.f, 100.f) / 100.f;
    r.helperShare = std::clamp(s.aggroHelpers, 0.f, 100.f) / 100.f;
    {
        std::scoped_lock lock(g_rulesMtx);
        g_rules = r;
        g_rulesNew = true;
    }
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "aggro: aggro_rules {}, aggro_order {}, aggro_sight {}; switch at +{:.0f}% threat, at most {:.0f}% of "
                    "the enemies on one player, dropped beyond {:.0f} m or {:.1f} s out of sight, taunt at {:.0f}% of "
                    "full health in one hit for {:.1f} s, sneaking builds {:.0f}%, helpers count {:.0f}%",
              s.aggroRules, s.aggroOrder, s.aggroSight, r.stickiness * 100.f, r.spreadCap * 100.f, r.dropRange, r.lostSightSec,
              r.tauntHit * 100.f, r.tauntSec, r.stealthFactor * 100.f, r.helperShare * 100.f);
    }
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }

void noteHit(std::uint32_t enemyRef, NetId attacker, float fraction) {
    if (!g_on || !attacker || !(fraction > 0.f)) return;
    g_enemies[enemyRef].guestDamage += fraction;
    g_director.damage(enemyRef, attacker, fraction);
}

void update(NetId own, const std::vector<npcs::Sample>& samples) {
    if (!g_on || own == kInvalidNetId) return;
    const auto now = clock::now();
    if (g_lastAt != clock::time_point{} && now - g_lastAt < std::chrono::milliseconds(500)) return;
    const float dt = g_lastAt == clock::time_point{} ? 0.5f
                                                      : (std::min)(std::chrono::duration<float>(now - g_lastAt).count(), 2.f);
    g_lastAt = now;
    {
        std::scoped_lock lock(g_rulesMtx);
        if (g_rulesNew) {
            g_rulesNew = false;
            g_director.setRules(g_rules);
        }
    }
    // Reading an enemy's target goes through the game's handle lookup, which is only
    // called when the Address Library really has it (its own lookup doesn't check).
    static const bool handles = [] {
        const auto lookup = RE::ID::BSPointerHandle::BSPointerHandleManagerInterface::GetSmartPointer;
        const bool ok = crash_log::knowsId(lookup.id()) && rtti::inGameImage(lookup.address());
        if (!ok) LOG_W(Sync, "aggro: off: the Address Library has no handle lookup (id {}), so targets can't be read", lookup.id());
        return ok;
    }();
    if (!handles) return;
    static const bool hostility = [] {
        const auto id = RE::ID::Actor::GetHostileToActor;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok) LOG_W(Sync, "aggro: the Address Library has no hostility check (id {}); allies that turn on a player count as enemies", id.id());
        return ok;
    }();
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    if (static_cast<unsigned>(player->gunState) == 8u || static_cast<unsigned>(player->meleeAttackState) != 0u)
        g_ownAttackAt = now;
    const bool ownAttack = g_ownAttackAt != clock::time_point{} && now - g_ownAttackAt < std::chrono::seconds(3);

    // The party as the host's game has it: its own character, and the others' stand-ins.
    std::vector<Member> party;
    party.push_back({own, player, player->IsSneaking(), player->lifeState == 7 || player->lifeState == 8, "the host"});
    for (const auto& s : Puppets::get().standIns())
        party.push_back({s.avatar, s.actor, (s.state.flags & ActorFlags::kSneaking) != 0,
                         (s.state.flags & ActorFlags::kDowned) != 0, std::format("player {}", s.avatar)});
    const auto memberOf = [&](const RE::Actor* a) -> NetId {
        if (!a) return kInvalidNetId;
        for (const auto& m : party)
            if (m.actor == a) return m.id;
        return kInvalidNetId;
    };

    int fighting = 0, sightCalls = 0;
    std::unordered_map<NetId, int> onNow;  // enemies the game has attacking each of us right now
    std::unordered_map<std::uint32_t, RE::Actor*> actors;
    for (const auto& smp : samples) {
        if (smp.state.flags & ActorFlags::kDead) {
            g_enemies.erase(smp.refForm);
            g_director.forget(smp.refForm);
            continue;
        }
        auto* form = RE::TESForm::GetFormByID(smp.refForm);
        auto* actor = form ? form->As<RE::Actor>() : nullptr;
        if (!actor || actor->IsDisabled() || !actor->Get3D() || isDead(actor)) continue;

        // Only someone hostile to the host's character is an enemy. Second Steam test: the
        // host punched a guest's stand-in, Codsworth went for the stand-in, and the rules
        // here counted Codsworth as an enemy "in the fight".
        if (hostility && !actor->GetHostileToActor(player)) {
            if (const auto was = g_enemies.find(smp.refForm); was != g_enemies.end()) {
                LOG_D(Sync, "aggro: {:08X} ({}) is not hostile to the host; not an enemy", smp.refForm, was->second.name);
                g_enemies.erase(was);
                g_director.forget(smp.refForm);
            }
            continue;
        }

        // Who the game has it attacking right now.
        const auto targetPtr = actor->currentCombatTarget.get();
        const NetId gameTarget = memberOf(targetPtr.get());
        auto found = g_enemies.find(smp.refForm);
        if (gameTarget == kInvalidNetId) {
            // Not on one of us. It stays ours for five seconds after it last was (the game
            // may be between targets), then it is none of our business.
            if (found == g_enemies.end()) continue;
            auto& e = found->second;
            e.lastHealth = smp.state.health;
            e.guestDamage = 0.f;
            if (e.partyTargetAt == clock::time_point{} || now - e.partyTargetAt > std::chrono::seconds(5)) {
                if (e.partyTargetAt != clock::time_point{})
                    LOG_D(Sync, "aggro: {:08X} ({}) no longer attacks anyone of the party; left to the game", smp.refForm, e.name);
                g_enemies.erase(found);
                g_director.forget(smp.refForm);
                continue;
            }
        }
        auto& e = found == g_enemies.end() ? g_enemies[smp.refForm] : found->second;
        if (e.name.empty()) e.name = nameOf(actor);
        e.gameTarget = gameTarget;
        if (gameTarget != kInvalidNetId) {
            if (e.partyTargetAt == clock::time_point{})
                LOG_D(Sync, "aggro: {:08X} ({}) is in the fight: the game has it attacking {}", smp.refForm, e.name,
                      label(party, gameTarget));
            e.partyTargetAt = now;
        }
        ++fighting;
        actors[smp.refForm] = actor;
        if (gameTarget != kInvalidNetId) ++onNow[gameTarget];

        // Rule 1 and 9: what it lost since the last look, and to whom.
        const float health = smp.state.health;
        if (e.lastHealth >= 0.f) {
            const float rest = (e.lastHealth - health) - e.guestDamage;
            if (rest > 0.01f) {
                g_director.damage(smp.refForm, own, rest, !ownAttack);
                if (e.logs++ < 12)
                    LOG_D(Sync, "aggro: {:08X} ({}) lost {:.1f}% of its health to {}", smp.refForm, e.name, rest * 100.f,
                          ownAttack ? "the host" : "the host's side while the host was not attacking (companion, turret "
                                                   "or someone else): counted in part");
            }
        }
        e.lastHealth = health;
        e.guestDamage = 0.f;

        const auto here = actor->GetPosition();
        std::vector<threat::PlayerView> views;
        for (const auto& m : party) {
            const auto p = m.actor->GetPosition();
            const float d = std::sqrt((p.x - here.x) * (p.x - here.x) + (p.y - here.y) * (p.y - here.y) +
                                      (p.z - here.z) * (p.z - here.z)) / kUnitsPerMeter;
            bool seen = true;  // not known = seen
            if (g_sight) {
                auto& s = g_sightCache[pairKey(smp.refForm, m.id)];
                if (s.answeredAt != clock::time_point{} && now - s.answeredAt < std::chrono::seconds(3)) seen = s.sees;
                if (sightCalls < 12 && d <= g_director.rules().dropRange && now - s.askedAt > std::chrono::seconds(1)) {
                    s.askedAt = now;
                    ++sightCalls;
                    ++g_sightAsked;
                    const bool sent = scriptHasSight(actor, m.actor, [enemy = smp.refForm, who = m.id](bool answered, bool sees) {
                        onSight(enemy, who, answered, sees);
                    });
                    if (!sent) ++g_sightRefused;
                }
            }
            views.push_back({m.id, d, seen, m.sneaking, m.downed});
        }
        g_director.observe(smp.refForm, gameTarget, std::move(views));
    }

    int moved = 0;
    std::unordered_map<NetId, int> load;
    for (const auto& o : g_director.decide(dt)) {
        const auto ait = actors.find(o.enemy);
        const auto eit = g_enemies.find(o.enemy);
        if (ait == actors.end() || eit == g_enemies.end() || !o.target) continue;
        auto& e = eit->second;
        ++load[o.target];
        if (o.changed) {
            ++moved;
            LOG_I(Sync, "aggro: {:08X} ({}) goes for {} now, was on {} ({}; threat {:.1f} against {:.1f}); the game has it on {}",
                  o.enemy, e.name, label(party, o.target), label(party, o.previous), threat::toString(o.reason), o.threat,
                  o.previousThreat, label(party, e.gameTarget));
        }
        if (o.target == e.gameTarget) {
            e.ordered = o.target;
            continue;
        }
        // The game has it on someone else. Tell it, and again every two seconds while the
        // game keeps overruling us.
        if (!g_order) continue;
        if (e.ordered == o.target && now - e.orderAt < std::chrono::seconds(2)) continue;
        RE::Actor* target = nullptr;
        for (const auto& m : party)
            if (m.id == o.target) target = m.actor;
        if (!target) continue;
        const bool repeat = e.ordered == o.target;
        e.ordered = o.target;
        e.orderAt = now;
        const bool sent = scriptStartCombat(ait->second, target);
        ++(sent ? g_ordersSent : g_ordersRefused);
        ++e.orders;
        if (repeat) ++e.repeats;
        if (!sent && !e.refusedLogged) {
            e.refusedLogged = true;
            LOG_W(Sync, "aggro: {:08X} ({}): telling it to attack {} was REFUSED", o.enemy, e.name, label(party, o.target));
        } else if (repeat && (e.repeats == 1 || e.repeats % 10 == 0)) {
            LOG_D(Sync, "aggro: {:08X} ({}) was told to attack {} but the game still has it on {}; told again ({} times)",
                  o.enemy, e.name, label(party, o.target), label(party, e.gameTarget), e.repeats + 1);
        } else if (!repeat) {
            LOG_D(Sync, "aggro: {:08X} ({}) told to attack {} (call sent)", o.enemy, e.name, label(party, o.target));
        }
    }

    g_enemiesOn = std::move(onNow);
    g_enemiesOnAt = now;

    if (now - g_summaryAt > std::chrono::seconds(10)) {
        g_summaryAt = now;
        std::vector<std::string> lines;
        if (fighting || !g_enemies.empty()) {
            std::string on;
            for (const auto& m : party) on += std::format("{}{} on {}", on.empty() ? "" : ", ", load[m.id], m.label);
            lines.push_back(std::format("aggro: {} enemies in the fight ({}); {} told whom to attack so far ({} calls "
                                        "refused); sight: {} asked, {} answered ({} could not see), {} refused, {} without "
                                        "an answer",
                                        fighting, on, g_ordersSent, g_ordersRefused, g_sightAsked, g_sightAnswered, g_sightUnseen,
                                        g_sightRefused, g_sightNoAnswer));
            LOG_D(Sync, "{}", lines.back());
        }
        // Answers older than a minute belong to enemies long gone.
        for (auto it = g_sightCache.begin(); it != g_sightCache.end();)
            it = now - it->second.askedAt > std::chrono::seconds(60) ? g_sightCache.erase(it) : std::next(it);
        std::scoped_lock lock(g_debugMtx);
        g_debug = std::move(lines);
    }
    (void)moved;
}

int enemiesOn(NetId avatar) {
    if (g_enemiesOnAt == clock::time_point{} || clock::now() - g_enemiesOnAt > std::chrono::seconds(2)) return -1;
    const auto it = g_enemiesOn.find(avatar);
    return it == g_enemiesOn.end() ? 0 : it->second;
}

void clear() {
    g_enemiesOn.clear();
    g_enemiesOnAt = {};
    if (!g_enemies.empty()) LOG_I(Sync, "aggro: session over; {} enemies left to the game", g_enemies.size());
    g_enemies.clear();
    g_sightCache.clear();
    g_director.clear();
    g_lastAt = {};
    std::scoped_lock lock(g_debugMtx);
    g_debug.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::aggro
