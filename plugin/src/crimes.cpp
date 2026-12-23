#include "crimes.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "intro_skip.h"
#include "load_watch.h"

namespace wp::plugin::crimes {
namespace {

using clock = std::chrono::steady_clock;

// The two bits of a faction's flags the game sets while playing (the others come from its record).
constexpr std::uint32_t kBitExpelled = 1u << 2, kBitEnemy = 1u << 3;
// What a save has to keep of a faction (the game's change flags).
constexpr std::uint32_t kChangeFlags = 1u << 1, kChangeReactions = 1u << 2;

struct Stance {
    std::uint8_t  flags = 0;
    std::uint32_t violent = 0, nonViolent = 0;
    bool          operator==(const Stance&) const = default;
};
using Pair = std::pair<std::uint32_t, std::uint32_t>;  // faction, the faction it reacts to

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false}, g_host{false};
std::mutex                g_mtx;  // g_out
std::vector<FactionState> g_out;

// Game thread only.
std::vector<RE::TESFaction*>              g_factions;     // every faction of the load order
std::unordered_map<std::uint32_t, Stance> g_known;        // as each stood when we last looked
std::map<Pair, std::uint8_t>              g_knownReact;
bool                                      g_looked = false, g_lookedReact = false;
std::unordered_map<std::uint32_t, FactionState> g_heard;      // the latest word of the others per faction
std::map<Pair, FactionState>                    g_heardReact;
std::set<Pair>                                  g_sessionPairs;  // pairs the party changed this session
clock::time_point g_lookAt{}, g_reactAt{}, g_summaryAt{};
std::uint64_t     g_told = 0, g_got = 0, g_done = 0, g_same = 0, g_failed = 0;
int               g_logs = 0;

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

std::string nameOf(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    if (!form) return std::format("{:08X}", id);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", id) : std::format("{:08X} '{}'", id, name);
}

const char* reactionName(std::uint8_t r) {
    switch (r) {
        case 1: return "enemy";
        case 2: return "ally";
        case 3: return "friend";
        default: return "neutral";
    }
}

std::string describe(const Stance& s) {
    return std::format("bounty {} violent + {} other{}{}", s.violent, s.nonViolent,
                       (s.flags & FactionState::kEnemy) ? ", the players are its enemy" : "",
                       (s.flags & FactionState::kExpelled) ? ", the players are expelled" : "");
}

RE::TESFaction* factionOf(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    return form ? form->As<RE::TESFaction>() : nullptr;
}

Stance read(RE::TESFaction* f, RE::PlayerCharacter* player) {
    Stance s;
    const auto flags = f->data.flags;
    if (flags & kBitExpelled) s.flags |= FactionState::kExpelled;
    if (flags & kBitEnemy) s.flags |= FactionState::kEnemy;
    if (const auto it = player->crimeGoldMap.find(f); it != player->crimeGoldMap.end()) {
        s.violent = it->second.violent;
        s.nonViolent = it->second.nonViolent;
    }
    return s;
}

void write(RE::TESFaction* f, RE::PlayerCharacter* player, const Stance& s) {
    auto flags = f->data.flags & ~(kBitExpelled | kBitEnemy);
    if (s.flags & FactionState::kExpelled) flags |= kBitExpelled;
    if (s.flags & FactionState::kEnemy) flags |= kBitEnemy;
    if (flags != f->data.flags) {
        f->data.flags = flags;
        f->AddChange(kChangeFlags);  // so it is in our save too
    }
    if (const auto it = player->crimeGoldMap.find(f); it != player->crimeGoldMap.end()) {
        it->second.violent = s.violent;
        it->second.nonViolent = s.nonViolent;
    } else if (s.violent || s.nonViolent) {
        RE::CrimeGoldStruct gold{};
        gold.violent = s.violent;
        gold.nonViolent = s.nonViolent;
        gold.totalViolentAccumulated = s.violent;
        gold.totalNonViolentAccumulated = s.nonViolent;
        player->crimeGoldMap.emplace(static_cast<const RE::TESFaction*>(f), gold);
    }
}

void queue(const FactionState& f) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 8000) g_out.push_back(f);
    ++g_told;
}

// How one faction treats another right now; -1 when its list has no entry for it.
int reactionOf(RE::TESFaction* f, std::uint32_t other, RE::GROUP_REACTION** entry = nullptr) {
    int n = 0;
    for (auto* r : f->reactionList) {
        if (++n > 4096) break;
        if (!r || !r->form || r->form->GetFormID() != other) continue;
        if (entry) *entry = r;
        return static_cast<int>(r->fightReaction) & 3;
    }
    return -1;
}

// Sets how `faction` treats `other`. False when our game has no such factions.
bool doReaction(const FactionState& in, const std::string& who) {
    auto* a = factionOf(in.faction);
    auto* b = factionOf(in.other);
    if (!a || !b) return false;
    RE::GROUP_REACTION* entry = nullptr;
    const int before = reactionOf(a, in.other, &entry);
    if ((before < 0 ? 0 : before) == in.reaction) {
        g_knownReact[{in.faction, in.other}] = in.reaction;
        ++g_same;
        return true;
    }
    const char* how = "its entry";
    if (entry) {
        entry->fightReaction = static_cast<RE::FIGHT_REACTION>(in.reaction);
        a->AddChange(kChangeReactions);
    } else {
        // No entry yet: the console's SetEnemy / SetAlly makes one (in both directions; the
        // other direction is put back to what it was, where it had an entry).
        how = "the console";
        RE::GROUP_REACTION* back = nullptr;
        const int backBefore = reactionOf(b, in.faction, &back);
        const auto ids = std::format("{} {}", consoleId(in.faction), consoleId(in.other));
        intro_skip::runConsole(in.reaction == 1 ? std::format("setenemy {}", ids)
                                                : std::format("setally {}{}", ids, in.reaction == 3 ? " 1 1" : ""));
        if (reactionOf(a, in.other, &entry) >= 0 && entry) entry->fightReaction = static_cast<RE::FIGHT_REACTION>(in.reaction);
        if (backBefore >= 0 && back) back->fightReaction = static_cast<RE::FIGHT_REACTION>(backBefore);
        // Whatever the other direction is now, it is no news of ours.
        if (const int now = reactionOf(b, in.faction); now >= 0) g_knownReact[{in.other, in.faction}] = static_cast<std::uint8_t>(now);
    }
    const bool ok = reactionOf(a, in.other) == in.reaction;
    g_knownReact[{in.faction, in.other}] = in.reaction;
    if (ok) ++g_done;
    else ++g_failed;
    if (g_logs < 400) {
        ++g_logs;
        if (ok)
            LOG_I(Sync, "crimes: {}: {} now treats {} as {} (was {}); done here too (by {})", who, nameOf(in.faction),
                  nameOf(in.other), reactionName(in.reaction), before < 0 ? "not set" : reactionName(static_cast<std::uint8_t>(before)),
                  how);
        else
            LOG_W(Sync, "crimes: {}: {} now treats {} as {}, but ours did not take it (by {})", who, nameOf(in.faction),
                  nameOf(in.other), reactionName(in.reaction), how);
    }
    return true;
}

// Sets a faction's stance towards the players as another game has it.
bool doStance(const FactionState& in, const std::string& who) {
    auto* f = factionOf(in.faction);
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!f || !player) return false;
    const Stance want{in.flags, in.violent, in.nonViolent};
    const Stance before = read(f, player);
    g_known[in.faction] = want;  // what the others already know needs no word back
    if (before == want) {
        ++g_same;
        return true;
    }
    write(f, player, want);
    const bool ok = read(f, player) == want;
    if (ok) ++g_done;
    else ++g_failed;
    if (g_logs < 400) {
        ++g_logs;
        if (ok)
            LOG_I(Sync, "crimes: {}: {} stands at {} (ours was {}); set here too", who, nameOf(in.faction), describe(want),
                  describe(before));
        else
            LOG_W(Sync, "crimes: {}: {} stands at {}, but ours still reads {}", who, nameOf(in.faction), describe(want),
                  describe(read(f, player)));
    }
    return true;
}

std::string whoOf(const FactionState& f) {
    return f.player == kNoPlayer ? std::string("in the host's game") : std::format("player {}", static_cast<int>(f.player));
}

// Every faction's stance towards the players. The host tells all of it at its first look
// (its game is the truth); after that, and on a guest, only what changed.
void lookStances() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    const bool first = !g_looked;
    g_looked = true;
    const bool host = g_host;
    int toldAll = 0;
    for (auto* f : g_factions) {
        const auto id = f->GetFormID();
        const Stance now = read(f, player);
        const auto [it, added] = g_known.try_emplace(id, now);
        if (added) {
            // Never looked at before. The host says how it stands; a guest says nothing
            // (its own save is not the truth) and takes the host's word below.
            if (host && first) {
                queue({kNoPlayer, id, 0, now.flags, now.violent, now.nonViolent, 0});
                ++toldAll;
            }
            continue;
        }
        if (it->second == now) continue;
        const Stance before = it->second;
        it->second = now;
        queue({kNoPlayer, id, 0, now.flags, now.violent, now.nonViolent, 0});
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "crimes: in our game {} now stands at {} (was {}); the others are told", nameOf(id), describe(now),
                  describe(before));
        }
    }
    if (toldAll) LOG_I(Sync, "crimes: we host: how {} factions stand towards the players in our game is told to the party", toldAll);
    if (first && !host && !g_heard.empty()) {
        // A save was loaded on a guest: back to what the party last said.
        int again = 0;
        for (const auto& [id, f] : g_heard) again += doStance(f, "after loading, as last heard");
        LOG_I(Sync, "crimes: a save was loaded; {} factions set back to how the party last had them", again);
    }
}

// How the factions treat each other (a quest sets two at war, or the players' own faction
// against one). Only changes are told.
void lookReactions() {
    const bool first = !g_lookedReact;
    g_lookedReact = true;
    std::map<Pair, std::uint8_t> now;
    for (auto* f : g_factions) {
        const auto id = f->GetFormID();
        int n = 0;
        for (auto* r : f->reactionList) {
            if (++n > 4096) break;
            if (!r || !r->form) continue;
            const auto other = r->form->GetFormID();
            if (other >= 0xFF000000u || !r->form->Is(RE::ENUM_FORM_ID::kFACT)) continue;
            now[{id, other}] = static_cast<std::uint8_t>(static_cast<int>(r->fightReaction) & 3);
        }
    }
    if (!first) {
        const auto tell = [](const Pair& key, std::uint8_t reaction, int before) {
            queue({kNoPlayer, key.first, key.second, 0, 0, 0, reaction});
            if (g_sessionPairs.size() < 4000) g_sessionPairs.insert(key);
            if (g_logs < 400) {
                ++g_logs;
                LOG_I(Sync, "crimes: in our game {} now treats {} as {} (was {}); the others are told", nameOf(key.first),
                      nameOf(key.second), reactionName(reaction), before < 0 ? "not set" : reactionName(static_cast<std::uint8_t>(before)));
            }
        };
        for (const auto& [key, reaction] : now) {
            const auto was = g_knownReact.find(key);
            if (was == g_knownReact.end()) {
                if (reaction != 0) tell(key, reaction, -1);
            } else if (was->second != reaction) {
                tell(key, reaction, was->second);
            }
        }
        for (const auto& [key, reaction] : g_knownReact)
            if (reaction != 0 && !now.count(key)) tell(key, 0, reaction);
    }
    g_knownReact = std::move(now);
    if (!first || g_sessionPairs.empty()) return;
    if (g_host) {
        // The host loaded a save: how the pairs the party changed this session stand in it now.
        for (const auto& key : g_sessionPairs) {
            const auto it = g_knownReact.find(key);
            queue({kNoPlayer, key.first, key.second, 0, 0, 0, it != g_knownReact.end() ? it->second : std::uint8_t{0}});
        }
        LOG_I(Sync, "crimes: we host and a save was loaded; how {} pairs of factions stand in it is told again", g_sessionPairs.size());
    } else {
        // A guest loaded a save: back to what the party last said.
        for (const auto& [key, f] : g_heardReact) doReaction(f, "after loading, as last heard");
    }
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncCrimes; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "crimes: sync_crimes 0; bounties and hostile factions are each player's own");
        return;
    }
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) {
        LOG_W(Sync, "crimes: the game gave no data handler; bounties and factions are NOT shared");
        g_on = false;
        return;
    }
    int crime = 0;
    for (auto* f : data->GetFormArray<RE::TESFaction>()) {
        if (!f || f->GetFormID() >= 0xFF000000u || g_factions.size() >= 6000) continue;
        g_factions.push_back(f);
        crime += (f->data.flags & (1u << 6)) != 0;
    }
    LOG_I(Sync, "crimes: watching {} factions ({} keep a bounty): the players' bounty, enemy and expelled flags once a second, "
                "how they treat each other every 2 s (sync_crimes = 1)",
          g_factions.size(), crime);
}

void setHost(bool host) { g_host = host; }

std::vector<FactionState> take() {
    g_active = true;
    std::vector<FactionState> out;
    std::scoped_lock lock(g_mtx);
    // A few hundred at most per tick, so the host's first table does not go out in one burst.
    if (g_out.size() <= 200) {
        out.swap(g_out);
    } else {
        out.assign(g_out.begin(), g_out.begin() + 200);
        g_out.erase(g_out.begin(), g_out.begin() + 200);
    }
    return out;
}

void apply(const FactionState& f) {
    if (!g_on || !f.faction || f.reaction > 3) return;
    ++g_got;
    if (f.other) {
        if (g_heardReact.size() < 4000 || g_heardReact.count({f.faction, f.other})) g_heardReact[{f.faction, f.other}] = f;
        if (g_sessionPairs.size() < 4000) g_sessionPairs.insert({f.faction, f.other});
        doReaction(f, whoOf(f));
        return;
    }
    if (g_heard.size() < 8000 || g_heard.count(f.faction)) g_heard[f.faction] = f;
    doStance(f, whoOf(f));
}

void onFrame() {
    if (!g_on || !g_active) return;
    // Behind a loading screen may stand another save, with its own bounties: we look afresh
    // afterwards (the host then tells its table again, a guest goes back to what it heard).
    if (load_watch::loading()) {
        g_known.clear();
        g_knownReact.clear();
        g_looked = g_lookedReact = false;
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const auto now = clock::now();
    if (now - g_lookAt >= std::chrono::seconds(1)) {
        g_lookAt = now;
        lookStances();
    }
    if (now - g_reactAt >= std::chrono::seconds(2)) {
        g_reactAt = now;
        lookReactions();
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        if (g_told || g_got)
            LOG_I(Sync, "crimes: so far {} of ours told, {} heard ({} set here, {} already so, {} failed)", g_told, g_got, g_done,
                  g_same, g_failed);
    }
}

void clear() {
    g_active = false;
    g_host = false;
    g_known.clear();
    g_knownReact.clear();
    g_looked = g_lookedReact = false;
    g_heard.clear();
    g_heardReact.clear();
    g_sessionPairs.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::crimes
