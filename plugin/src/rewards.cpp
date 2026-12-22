#include "rewards.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "quests.h"
#include "rtti_peek.h"

namespace wp::plugin::rewards {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;
constexpr std::uint8_t  kOwnGame = 0xFE;  // who a share of a reward came from: our own game

// A hand-over waits this long for a quest of ours to move on (the line that pays is often
// spoken some seconds before the stage is set), and a quest that moved on covers what is
// handed over for kQuestWindow after it.
constexpr auto kWaitForQuest = std::chrono::seconds(8);
constexpr auto kQuestWindow = std::chrono::seconds(3);
// A talk still counts this long after its menu closed (the last line pays as it ends).
constexpr auto kTalkTail = std::chrono::seconds(4);
// Our own game gets this long to hand over the same by itself before we do it.
constexpr auto kWaitOwn = std::chrono::seconds(2);
// What our game handed over, or we gave, counts against the same reward told again by
// another player for this long.
constexpr auto kSameReward = std::chrono::seconds(15);
// What this mod adds by console is expected for this long.
constexpr auto kOursFor = std::chrono::seconds(5);

std::atomic<bool> g_on{true}, g_installed{false}, g_watching{false};

struct Raw {
    std::uint32_t     item = 0;
    std::uint32_t     count = 0;
    clock::time_point at{};
};
std::mutex               g_mtx;  // g_raw, g_ours, g_out, g_takeAt, g_debug
std::vector<Raw>         g_raw;      // from the game's event, any thread
std::vector<Raw>         g_ours;     // what this mod is adding itself
std::vector<Handed>      g_out;
clock::time_point        g_takeAt{};
std::vector<std::string> g_debug;

// Game thread only.
struct Given {  // a hand-over by our own game, not yet known to be a reward or not
    std::uint32_t     item = 0;
    std::uint32_t     count = 0;
    clock::time_point at{};
    bool              talk = false;  // came during a talk
};
std::deque<Given> g_waiting;
// What our player has of a reward already: handed over by our own game, or given by us on
// another player's word. Each unit counts once against each other player's word.
struct Share {
    std::uint32_t     item = 0;
    std::uint32_t     count = 0;
    std::uint8_t      from = kOwnGame;  // whose word it was given on
    clock::time_point at{};
    std::vector<std::pair<std::uint8_t, std::uint32_t>> used = {};  // how much each player's word has counted of it
};
std::deque<Share> g_shares;
struct Told {
    QuestReward       r;
    std::string       who;
    clock::time_point at{};
};
std::deque<Told>  g_told;
clock::time_point g_talkAt{};      // the dialogue menu was last seen open
clock::time_point g_summaryAt{};
std::uint64_t g_seen = 0, g_oursSeen = 0, g_notReward = 0, g_sent = 0, g_sentItems = 0, g_heard = 0, g_gave = 0,
              g_gaveItems = 0, g_hadAlready = 0, g_unknown = 0;
int           g_logs = 0;

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", formId) : std::format("'{}' ({:08X})", name, formId);
}

// The game tells every sink about every move of items from one inventory to another.
class Sink final : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& e,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        if (!g_on.load(std::memory_order_relaxed) || !g_watching.load(std::memory_order_relaxed))
            return RE::BSEventNotifyControl::kContinue;
        // Into our own player's inventory, from no other holder (a container, a body, a
        // vendor) and not as an object that lay in the world: handed over by a script.
        if (e.newContainerFormID != kPlayerRef || e.oldContainerFormID != 0 || e.referenceFormID != 0 ||
            e.itemCount <= 0 || !e.baseObjectFormID || e.baseObjectFormID >= 0xFF000000u)
            return RE::BSEventNotifyControl::kContinue;
        std::scoped_lock lock(g_mtx);
        if (g_raw.size() < 1024)
            g_raw.push_back({e.baseObjectFormID, static_cast<std::uint32_t>(e.itemCount), clock::now()});
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

bool menuOpen(const char* name) {
    auto* ui = RE::UI::GetSingleton();
    return ui && ui->GetMenuOpen(name);
}

// Menus in which things appear in the inventory that nobody handed over: made at a bench,
// typed into the console.
bool makingMenuOpen() {
    for (const char* name : {"Console", "ExamineMenu", "CookingMenu", "WorkshopMenu", "LoadingMenu"})
        if (menuOpen(name)) return true;
    return false;
}

void publish() {
    std::scoped_lock lock(g_mtx);
    g_debug = {std::format("rewards: quest_rewards {}; {} hand-overs to our player seen ({} this mod's own, {} no reward); "
                           "{} told to the party ({} items); {} heard, {} given here ({} items), {} our game had handed "
                           "over itself, {} unknown here",
                           g_on.load(), g_seen, g_oursSeen, g_notReward, g_sent, g_sentItems, g_heard, g_gave, g_gaveItems,
                           g_hadAlready, g_unknown)};
}

// A reward of our own game: the party is told, and it counts as what we have of it.
void tell(const Given& g, std::uint32_t quest, const char* why) {
    g_shares.push_back({g.item, g.count, kOwnGame, g.at});
    bool sending = false;
    {
        std::scoped_lock lock(g_mtx);
        // Only while a session is sending.
        sending = clock::now() - g_takeAt < std::chrono::seconds(2);
        if (sending && g_out.size() < 256) g_out.push_back({g.item, g.count, quest});
    }
    if (!sending) return;
    ++g_sent;
    g_sentItems += g.count;
    if (g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "rewards: our player was handed {} x {} ({}); the whole party gets it", g.count, nameOf(g.item), why);
    }
}

// How much of `count` our player has already, for a reward told by player `from`.
std::uint32_t covered(std::uint32_t item, std::uint32_t count, std::uint8_t from) {
    std::uint32_t had = 0;
    for (auto& s : g_shares) {
        if (had >= count) break;
        if (s.item != item || s.from == from) continue;
        auto it = std::find_if(s.used.begin(), s.used.end(), [&](const auto& u) { return u.first == from; });
        if (it == s.used.end()) it = s.used.insert(s.used.end(), {from, 0u});
        if (it->second >= s.count) continue;
        const auto part = (std::min)(s.count - it->second, count - had);
        it->second += part;
        had += part;
    }
    return had;
}

void give(const Told& t) {
    const auto& r = t.r;
    auto* form = RE::TESForm::GetFormByID(r.item);
    if (!form) {
        ++g_unknown;
        LOG_W(Sync, "rewards: {} was handed {} x {:08X}, which our game doesn't have; skipped", t.who, r.count, r.item);
        return;
    }
    const auto had = covered(r.item, r.count, r.player);
    const auto rest = r.count - had;
    if (!rest) {
        ++g_hadAlready;
        LOG_I(Sync, "rewards: {} was handed {} x {}; our player has that already (our own game handed it over, or "
                    "another player told of the same reward)",
              t.who, r.count, nameOf(r.item));
        return;
    }
    // Remembered as given on this player's word: the same reward told by a third player
    // is not given again, a second reward told by this one is.
    g_shares.push_back({r.item, rest, r.player, clock::now()});
    // The way the console and the game's own scripts add items: the game shows its "added" line.
    intro_skip::runConsole(std::format("player.additem {:08X} {}", r.item, rest));
    ++g_gave;
    g_gaveItems += rest;
    LOG_I(Sync, "rewards: {} was handed {} x {}{}; given to our player too{}", t.who, r.count, nameOf(r.item),
          r.quest ? std::format(" (quest {:08X})", r.quest) : std::string(" (in a talk)"),
          had ? std::format(": {} of them, our player had {} already", rest, had) : std::string());
}

}  // namespace

void configure(const Settings& s) { g_on = s.questRewards; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "rewards: quest_rewards 0; what a talk or quest hands a player stays that player's");
        return;
    }
    const auto id = RE::ID::TESContainerChangedEvent::GetEventSource;
    if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
        LOG_W(Sync, "rewards: the Address Library has no container event (id {}); rewards are NOT shared", id.id());
        g_on = false;
        return;
    }
    auto* source = RE::TESContainerChangedEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "rewards: the game gave no container event source; rewards are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "rewards: watching for what talks and quests hand our player (quest_rewards = 1)");
    publish();
}

void ours(std::uint32_t item, std::uint32_t count) {
    if (!item || !count) return;
    std::scoped_lock lock(g_mtx);
    if (g_ours.size() < 1024) g_ours.push_back({item, count, clock::now()});
}

std::vector<Handed> take() {
    std::vector<Handed> out;
    std::scoped_lock lock(g_mtx);
    g_takeAt = clock::now();
    g_watching = g_on.load();
    out.swap(g_out);
    return out;
}

void heard(const QuestReward& r, const std::string& who) {
    if (!g_on || !validQuestReward(r)) return;
    ++g_heard;
    if (g_told.size() < 1024) g_told.push_back({r, who, clock::now() + kWaitOwn});
}

void onFrame() {
    if (!g_on || !g_watching) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;  // loading, main menu
    const auto now = clock::now();
    if (menuOpen("DialogueMenu")) {
        if (now - g_talkAt > kTalkTail) LOG_D(Sync, "rewards: a talk began; what our player is handed in it is the party's");
        g_talkAt = now;
    }
    const bool talking = now - g_talkAt < kTalkTail;

    // What appeared in our player's inventory since the last frame.
    std::vector<Raw> raw;
    {
        std::scoped_lock lock(g_mtx);
        raw.swap(g_raw);
        std::erase_if(g_ours, [&](const Raw& o) { return !o.count || now - o.at > kOursFor; });
        for (auto& r : raw) {
            for (auto& o : g_ours) {
                if (o.item != r.item || !o.count || !r.count) continue;
                const auto part = (std::min)(o.count, r.count);
                o.count -= part;
                r.count -= part;
                g_oursSeen += part ? 1 : 0;
            }
        }
    }
    const bool making = !raw.empty() && makingMenuOpen();
    for (const auto& r : raw) {
        if (!r.count) continue;
        ++g_seen;
        if (making) {
            ++g_notReward;
            continue;
        }
        g_waiting.push_back({r.item, r.count, r.at, talking});
    }

    // Reward or not: a talk says so at once, a quest of ours moving on within the window too.
    const std::uint32_t quest = quests::ownChange(std::chrono::duration_cast<std::chrono::milliseconds>(kQuestWindow));
    while (!g_waiting.empty()) {
        const Given g = g_waiting.front();
        if (quest) {
            tell(g, quest, std::format("as quest {:08X} moved on", quest).c_str());
        } else if (g.talk) {
            tell(g, 0, "in a talk");
        } else if (now - g.at < kWaitForQuest) {
            break;  // may still turn out to be one; the ones behind it are newer
        } else {
            // Something else put it there (a plant picked, a script of the world): it still
            // counts as what our player has if another player is told the same.
            ++g_notReward;
            g_shares.push_back({g.item, g.count, kOwnGame, g.at});
            LOG_I(Sync, "rewards: our player got {} x {} outside a talk and with no quest of ours moving on; not shared",
                  g.count, nameOf(g.item));
        }
        g_waiting.pop_front();
    }

    // What the others were handed: ours gets the same, less what it has of it.
    while (!g_told.empty() && now >= g_told.front().at) {
        // Our own game may be handing the same over right now: those come first.
        bool ownPending = false;
        for (const auto& g : g_waiting) ownPending = ownPending || g.item == g_told.front().r.item;
        if (ownPending) {
            for (auto it = g_waiting.begin(); it != g_waiting.end();) {
                if (it->item != g_told.front().r.item) {
                    ++it;
                    continue;
                }
                g_shares.push_back({it->item, it->count, kOwnGame, it->at});
                it = g_waiting.erase(it);
            }
        }
        const Told t = std::move(g_told.front());
        g_told.pop_front();
        give(t);
    }
    std::erase_if(g_shares, [&](const Share& s) { return now - s.at > kSameReward; });

    if (now - g_summaryAt > std::chrono::seconds(60)) {
        g_summaryAt = now;
        publish();
        LOG_D(Sync, "rewards: so far {} told to the party ({} items), {} heard, {} given here ({} items), {} our game had "
                    "handed over itself; {} hand-overs were no reward",
              g_sent, g_sentItems, g_heard, g_gave, g_gaveItems, g_hadAlready, g_notReward);
    }
}

void clear() {
    g_watching = false;
    g_waiting.clear();
    g_shares.clear();
    g_told.clear();
    publish();
    std::scoped_lock lock(g_mtx);
    g_raw.clear();
    g_out.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::rewards
