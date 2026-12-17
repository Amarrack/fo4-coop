#include "wp/threat.h"

#include <algorithm>
#include <cmath>
#include <map>

namespace wp::threat {

const char* toString(Reason r) {
    switch (r) {
        case Reason::None: return "nobody to attack";
        case Reason::Keep: return "same target";
        case Reason::First: return "first target";
        case Reason::Higher: return "higher threat";
        case Reason::Taunt: return "taunted by a hard hit";
        case Reason::LostSight: return "lost sight of its target";
        case Reason::TooFar: return "its target is too far";
        case Reason::Downed: return "its target is down";
        case Reason::Gone: return "its target left";
        case Reason::Spread: return "too many enemies on one player";
        case Reason::OnlyOne: return "nobody else left";
    }
    return "?";
}

bool Director::reachable(const Entry& e) const { return e.present && e.distance <= rules_.dropRange; }

bool Director::valid(const Entry& e) const {
    return reachable(e) && !e.downed && e.unseenFor < rules_.lostSightSec;
}

float Director::threat(EnemyId enemy, PlayerId player) const {
    const auto it = enemies_.find(enemy);
    if (it == enemies_.end()) return 0.f;
    const auto p = it->second.players.find(player);
    return p == it->second.players.end() ? 0.f : p->second.threat;
}

void Director::damage(EnemyId enemy, PlayerId player, float fraction, bool helper) {
    if (!player || !(fraction > 0.f)) return;
    auto& en = enemies_[enemy];
    auto& e = en.players[player];
    // Rule 5: a sneaking player this enemy is not already fighting has not been found out.
    const bool hidden = e.sneaking && en.target != player && en.gameTarget != player;
    float gain = fraction * rules_.damageScale;
    if (helper) gain *= rules_.helperShare;
    if (hidden) gain *= rules_.stealthFactor;
    e.threat += gain;
    if (!helper && !hidden && fraction >= rules_.tauntHit) {
        en.tauntBy = player;
        en.tauntLeft = rules_.tauntSec;
    }
}

void Director::observe(EnemyId enemy, PlayerId gameTarget, std::vector<PlayerView> players) {
    auto& en = enemies_[enemy];
    en.observed = true;
    en.gameTarget = gameTarget;
    for (auto& [id, e] : en.players) e.present = false;
    for (const auto& v : players) {
        if (!v.player) continue;
        auto& e = en.players[v.player];
        e.present = true;
        e.distance = v.distance;
        e.seen = v.seen;
        e.sneaking = v.sneaking;
        e.downed = v.downed;
    }
}

std::vector<Order> Director::decide(float dt) {
    dt = std::clamp(dt, 0.f, 5.f);
    std::vector<Order> orders;
    // Kept per enemy for rule 7 below.
    struct Choice {
        Enemy*   en = nullptr;
        bool     taunted = false;
    };
    std::unordered_map<EnemyId, Choice> choices;

    for (auto it = enemies_.begin(); it != enemies_.end();) {
        auto& en = it->second;
        if (!en.observed) {
            en.idle += dt;
            if (en.idle > 10.f) it = enemies_.erase(it);
            else ++it;
            continue;
        }
        en.observed = false;
        en.idle = 0.f;

        // Rules 1, 2, 5, 8: what each player's threat is now.
        for (auto pit = en.players.begin(); pit != en.players.end();) {
            auto& e = pit->second;
            if (!e.present) {
                pit = en.players.erase(pit);
                continue;
            }
            e.unseenFor = e.seen ? 0.f : e.unseenFor + dt;
            if (e.distance > rules_.dropRange) {
                e.threat = 0.f;  // rule 8
            } else if (e.unseenFor >= rules_.lostSightSec) {
                e.threat *= std::pow(0.5f, dt);  // rule 2: halves every second
            } else {
                float gain = rules_.closePerSec * (1.f - e.distance / (std::max)(rules_.dropRange, 1.f));
                if (e.seen) gain += rules_.sightPerSec;
                if (e.sneaking) gain *= rules_.stealthFactor;
                e.threat += gain * dt;
                e.threat *= (std::max)(0.f, 1.f - rules_.fadePerSec * dt);
            }
            ++pit;
        }

        Order o;
        o.enemy = it->first;
        o.previous = en.target;
        const auto prev = en.players.find(en.target);
        o.previousThreat = prev == en.players.end() ? 0.f : prev->second.threat;

        // The best player by the normal rules: highest threat, the nearer one on a tie.
        const auto best = [&](auto&& ok) {
            PlayerId who = 0;
            const Entry* top = nullptr;
            for (const auto& [id, e] : en.players) {
                if (!ok(e)) continue;
                if (!top || e.threat > top->threat || (e.threat == top->threat && e.distance < top->distance) ||
                    (e.threat == top->threat && e.distance == top->distance && id < who)) {
                    top = &e;
                    who = id;
                }
            }
            return who;
        };
        const PlayerId top = best([&](const Entry& e) { return valid(e); });

        // What it holds now: our own decision, or (the first time) what the game chose.
        PlayerId current = en.target;
        if (!current && en.players.count(en.gameTarget)) current = en.gameTarget;
        const auto cur = en.players.find(current);
        const bool curValid = cur != en.players.end() && valid(cur->second);

        if (en.tauntLeft > 0.f) en.tauntLeft -= dt;
        const auto taunter = en.players.find(en.tauntBy);
        const bool taunted = en.tauntLeft > 0.f && taunter != en.players.end() && reachable(taunter->second) &&
                             !taunter->second.downed;
        if (!taunted) en.tauntBy = 0;

        if (taunted) {
            o.target = en.tauntBy;  // rule 4 beats rule 3
            o.reason = o.target == en.target ? Reason::Keep : Reason::Taunt;
        } else if (!top) {
            // Nobody by the normal rules. Rule 6: someone unseen first, a downed player last.
            PlayerId rest = best([&](const Entry& e) { return reachable(e) && !e.downed; });
            if (!rest) rest = best([&](const Entry& e) { return reachable(e); });
            o.target = rest;
            o.reason = !rest ? Reason::None : rest == en.target ? Reason::Keep : Reason::OnlyOne;
        } else if (curValid) {
            const float need = cur->second.threat * (1.f + rules_.stickiness);
            if (top != current && en.players[top].threat > need) {
                o.target = top;
                o.reason = Reason::Higher;
            } else {
                o.target = current;
                o.reason = en.target == current ? Reason::Keep : Reason::First;
            }
        } else {
            o.target = top;
            if (cur == en.players.end()) o.reason = en.target ? Reason::Gone : Reason::First;
            else if (!reachable(cur->second)) o.reason = Reason::TooFar;
            else if (cur->second.downed) o.reason = Reason::Downed;
            else o.reason = Reason::LostSight;
        }
        en.target = o.target;
        choices[o.enemy] = {&en, taunted};
        orders.push_back(o);
        ++it;
    }

    // Rule 7, after the ranking: no more than the cap on one player, as long as the
    // enemies moved away have someone else valid to go for.
    std::map<PlayerId, int> load;
    std::map<PlayerId, bool> anyValid;
    int fighting = 0;
    for (const auto& o : orders) {
        if (!o.target) continue;
        ++fighting;
        ++load[o.target];
        for (const auto& [id, e] : choices[o.enemy].en->players)
            if (valid(e)) anyValid[id] = true;
    }
    const int players = static_cast<int>(anyValid.size());
    if (fighting > 1 && players > 1) {
        const int cap = (std::max)(static_cast<int>(std::floor(rules_.spreadCap * static_cast<float>(fighting) + 1e-4f)),
                                   (fighting + players - 1) / players);
        for (auto& [player, count] : load) {
            while (count > cap) {
                // The enemy on this player that gives up least by moving.
                Order*   move = nullptr;
                PlayerId to = 0;
                float    least = 0.f;
                for (auto& o : orders) {
                    if (o.target != player) continue;
                    const auto& ch = choices[o.enemy];
                    if (ch.taunted) continue;
                    const float mine = ch.en->players[player].threat;
                    for (const auto& [id, e] : ch.en->players) {
                        if (id == player || !valid(e) || load[id] >= cap) continue;
                        // An enemy that was on that other player the round before goes back
                        // to it first, so the same enemies stay moved from round to round.
                        const float gap = mine - e.threat - (o.previous == id ? 1e9f : 0.f);
                        if (!move || gap < least || (gap == least && o.enemy < move->enemy)) {
                            move = &o;
                            to = id;
                            least = gap;
                        }
                    }
                }
                if (!move) break;
                --count;
                ++load[to];
                move->target = to;
                move->reason = to == move->previous ? Reason::Keep : Reason::Spread;
                choices[move->enemy].en->target = to;
            }
        }
    }

    for (auto& o : orders) {
        o.changed = o.target != o.previous;
        o.threat = o.target ? choices[o.enemy].en->players[o.target].threat : 0.f;
    }
    return orders;
}

}  // namespace wp::threat
