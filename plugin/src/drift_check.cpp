#include "drift_check.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "destruction.h"
#include "doors.h"
#include "load_watch.h"
#include "locks.h"
#include "npcs.h"
#include "objects.h"
#include "quests.h"
#include "session_role.h"
#include "wp/drift.h"

namespace wp::plugin::drift_check {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::size_t kQuestsALook = 24;  // of the party's quests, in turn (there are hundreds)

std::atomic<bool>  g_on{true}, g_guest{false}, g_host{false};
std::atomic<int>   g_everyMs{3000}, g_max{96};
std::atomic<float> g_range{60.f};
// Which kinds are compared (bit = the StateKind's number).
std::atomic<std::uint32_t> g_kinds{0xFFFFFFFFu};

std::mutex               g_mtx;  // g_out, g_answers, g_debug
std::vector<StateEntry>  g_out;
std::vector<Answer>      g_answers;
std::vector<std::string> g_debug;

// Game thread only.
struct Last {
    std::uint16_t     value = 0;
    clock::time_point since{}, seen{};
};
std::unordered_map<std::uint64_t, Last> g_last;  // how each thing stood at our last looks
clock::time_point g_lookAt{}, g_quietUntil{}, g_summaryAt{};
std::uint64_t     g_cursor = 0;       // the last thing sent: the next look goes on after it
std::size_t       g_questCursor = 0;
int               g_loadsSeen = -1;
std::uint64_t     g_looks = 0, g_sent = 0, g_fixesGot = 0, g_fixesDone = 0, g_asked = 0, g_answered = 0;
std::size_t       g_lastSeen = 0, g_lastStable = 0;
int               g_logs = 0;

bool wants(StateKind k) { return (g_kinds.load(std::memory_order_relaxed) & (1u << static_cast<unsigned>(k))) != 0; }

std::uint64_t keyOf(StateKind k, std::uint32_t ref) { return (static_cast<std::uint64_t>(k) << 32) | ref; }

// How long a thing must have stood the same in our game before the host is asked about it:
// a change that is still happening here is no drift. An actor gets longest: a kill move
// ends later in one game than in the other, and our own kill shot needs its way to the host.
clock::duration settleTime(StateKind k) {
    return k == StateKind::Actor ? std::chrono::seconds(10) : std::chrono::seconds(2);
}

std::string valueText(StateKind k, std::uint16_t v) {
    const char* name = wp::drift::valueName(k, v);
    return name ? std::string(name) : std::format("at stage {}", v);
}

// How one thing stands in our own game; nullopt when our game can't tell.
std::optional<std::uint16_t> here(StateKind kind, std::uint32_t ref) {
    int v = -1;
    switch (kind) {
        case StateKind::Door: v = doors::stateHere(ref); break;
        case StateKind::Lock: v = locks::stateHere(ref); break;
        case StateKind::Destruction: v = destruction::stageHere(ref); break;
        case StateKind::Item: v = objects::itemHere(ref); break;
        // Dead counts wherever the actor is; alive only where our game is playing it.
        case StateKind::Actor: v = npcs::lifeHere(ref, true); break;
        case StateKind::QuestStage:
        case StateKind::QuestDone: {
            quests::Standing s;
            if (!quests::standing(ref, s)) return std::nullopt;
            return kind == StateKind::QuestStage ? s.stage : static_cast<std::uint16_t>(s.completed ? 1 : 0);
        }
    }
    if (v < 0) return std::nullopt;
    return static_cast<std::uint16_t>(v);
}

// Everything around our own character that can be compared, as it stands right now.
std::vector<StateEntry> lookAround() {
    std::vector<StateEntry> all;
    const float range = g_range.load(std::memory_order_relaxed);
    const auto add = [&all](StateKind k, std::uint32_t ref, int v) {
        if (ref && ref < 0xFF000000u && v >= 0) all.push_back({k, ref, static_cast<std::uint16_t>(v)});
    };
    if (wants(StateKind::Door))
        for (const auto& r : objects::nearbyDoors(range)) add(StateKind::Door, r->GetFormID(), doors::stateHere(r->GetFormID()));
    if (wants(StateKind::Lock))
        for (const auto& r : objects::nearbyLocks(range)) add(StateKind::Lock, r->GetFormID(), locks::stateHere(r->GetFormID()));
    if (wants(StateKind::Destruction))
        for (const auto& [ref, stage] : destruction::stagesHere()) add(StateKind::Destruction, ref, stage);
    if (wants(StateKind::Item))
        for (const auto& r : objects::nearbyWorldItems(range)) add(StateKind::Item, r->GetFormID(), 1);
    if (wants(StateKind::Actor))
        for (const auto& r : objects::nearbyActorsToCheck(range)) add(StateKind::Actor, r->GetFormID(), npcs::lifeHere(r->GetFormID(), true));
    if (wants(StateKind::QuestStage)) {
        const auto quests = quests::standings();
        const std::size_t n = (std::min)(quests.size(), kQuestsALook);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& q = quests[(g_questCursor + i) % quests.size()];
            add(StateKind::QuestStage, q.quest, q.stage);
            add(StateKind::QuestDone, q.quest, q.completed ? 1 : 0);
        }
        if (!quests.empty()) g_questCursor = (g_questCursor + n) % quests.size();
    }
    return all;
}

void guestLook(clock::time_point now) {
    ++g_looks;
    const auto all = lookAround();
    g_lastSeen = all.size();
    // Only what has stood the same for a moment is worth asking about.
    std::vector<StateEntry> stable;
    for (const auto& e : all) {
        auto [it, fresh] = g_last.try_emplace(keyOf(e.kind, e.ref));
        auto& l = it->second;
        // Out of sight for a while (unloaded, or a quest whose turn only just came round
        // again): how it stood before says nothing about the time between.
        const bool quest = e.kind == StateKind::QuestStage || e.kind == StateKind::QuestDone;
        const bool gap = !fresh && !quest && now - l.seen > std::chrono::milliseconds(g_everyMs.load() * 3);
        if (fresh || gap || l.value != e.value) {
            l.value = e.value;
            l.since = now;
        }
        l.seen = now;
        // A quest's turn comes round only every so often, so it is sent each time; the host
        // acts on nothing it has not seen twice, a while apart.
        if (quest || now - l.since >= settleTime(e.kind)) stable.push_back(e);
    }
    if (g_last.size() > 30000) g_last.clear();
    g_lastStable = stable.size();
    if (stable.empty()) return;
    // In turn: on after what went last time, so a crowded place is covered over a few looks.
    std::sort(stable.begin(), stable.end(), [](const StateEntry& a, const StateEntry& b) {
        return keyOf(a.kind, a.ref) < keyOf(b.kind, b.ref);
    });
    const std::size_t max = static_cast<std::size_t>((std::max)(g_max.load(), 8));
    std::vector<StateEntry> send;
    if (stable.size() <= max) {
        send = std::move(stable);
    } else {
        auto first = std::find_if(stable.begin(), stable.end(),
                                  [](const StateEntry& e) { return keyOf(e.kind, e.ref) > g_cursor; });
        if (first == stable.end()) first = stable.begin();
        for (std::size_t i = 0, at = static_cast<std::size_t>(first - stable.begin()); i < max; ++i)
            send.push_back(stable[(at + i) % stable.size()]);
        g_cursor = keyOf(send.back().kind, send.back().ref);
    }
    g_sent += send.size();
    std::scoped_lock lock(g_mtx);
    // The session did not take the last look yet (a slow link): this one replaces it.
    g_out = std::move(send);
}

void publish() {
    std::scoped_lock lock(g_mtx);
    if (g_guest)
        g_debug = {std::format("drift: drift_check {}; guest: {} looks, {} things around us at the last one ({} settled), {} "
                               "sent to the host to compare; the host said {} stood differently, {} put right here",
                               g_on.load(), g_looks, g_lastSeen, g_lastStable, g_sent, g_fixesGot, g_fixesDone)};
    else if (g_host)
        g_debug = {std::format("drift: drift_check {}; host: guests asked about {} things, our game could tell {} of them",
                               g_on.load(), g_asked, g_answered)};
    else
        g_debug = {std::format("drift: drift_check {}; no session", g_on.load())};
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.driftCheck;
    g_everyMs = static_cast<int>(std::clamp(s.driftCheckSeconds, 1.f, 60.f) * 1000.f);
    g_max = std::clamp(s.driftCheckMax, 8, 512);
    g_range = std::clamp(s.driftCheckRange, 10.f, 150.f);
    std::uint32_t kinds = 0;
    for (auto name : s.driftCheckKinds) {
        for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const auto bit = [&kinds](StateKind k) { kinds |= 1u << static_cast<unsigned>(k); };
        if (name == "doors") bit(StateKind::Door);
        else if (name == "locks") bit(StateKind::Lock);
        else if (name == "destruction") bit(StateKind::Destruction);
        else if (name == "items") bit(StateKind::Item);
        else if (name == "actors") bit(StateKind::Actor);
        else if (name == "quests") {
            bit(StateKind::QuestStage);
            bit(StateKind::QuestDone);
        }
    }
    g_kinds = kinds;
}

void setRole(bool guest, bool host) {
    g_guest = guest;
    g_host = host;
}

std::vector<StateEntry> take() {
    std::vector<StateEntry> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void look(PlayerId guest, const StateCheck& said) {
    if (!g_on || !g_host) return;
    Answer a;
    a.guest = guest;
    a.said = said;
    // While our own loading screen is up our world is being put together: our game has no
    // word, the session answers from what it remembers.
    if (!load_watch::loading()) {
        for (const auto& e : said.entries) {
            if (!wants(e.kind)) continue;
            if (const auto v = here(e.kind, e.ref)) a.ours.push_back({e.kind, e.ref, *v});
        }
    }
    g_asked += said.entries.size();
    g_answered += a.ours.size();
    std::scoped_lock lock(g_mtx);
    if (g_answers.size() < 64) g_answers.push_back(std::move(a));
}

std::vector<Answer> takeAnswers() {
    std::vector<Answer> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_answers);
    return out;
}

void fix(const StateFix& f, PlayerId we) {
    if (!g_on || !g_guest) return;
    const auto now = clock::now();
    for (const auto& e : f.entries) {
        ++g_fixesGot;
        if (!wants(e.kind) || !e.ref || e.ref >= 0xFF000000u) continue;
        const auto ours = here(e.kind, e.ref);
        // It came right by itself while the host's answer was on its way, or it can't be
        // put right that way round.
        if (ours && (*ours == e.value || !wp::drift::fixable(e.kind, *ours, e.value))) continue;
        bool done = true;
        switch (e.kind) {
            case StateKind::Door: doors::apply(OpenState{kNoPlayer, e.ref, e.value != 0}); break;
            case StateKind::Lock: locks::apply(LockState{kNoPlayer, e.ref, e.value != 0}); break;
            case StateKind::Destruction:
                destruction::apply(Destruction{kNoPlayer, e.ref, static_cast<std::uint8_t>(e.value > 255 ? 255 : e.value)});
                break;
            case StateKind::Item:
                if (e.value == 0) objects::gone(ObjectGone{sessionHost(), e.ref}, we);
                else done = false;
                break;
            case StateKind::Actor: done = npcs::hostSaysLife(e.ref, e.value != 0); break;
            case StateKind::QuestStage:
                quests::apply(QuestProgress{sessionHost(), e.ref, QuestChange::Stage, e.value, false}, "the host's game (drift check)");
                break;
            case StateKind::QuestDone:
                if (e.value) quests::apply(QuestProgress{sessionHost(), e.ref, QuestChange::Completed, 0, false}, "the host's game (drift check)");
                else done = false;
                break;
        }
        if (done) ++g_fixesDone;
        // It is changing now: not asked about again until it has settled.
        if (auto it = g_last.find(keyOf(e.kind, e.ref)); it != g_last.end()) it->second.since = now;
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "drift: {} {:08X} is {} in our game and {} in the host's; {}", wp::drift::nameOf(e.kind), e.ref,
                  ours ? valueText(e.kind, *ours) : std::string("not readable"), valueText(e.kind, e.value),
                  done ? "ours is put right" : "nothing could be done here");
        }
    }
}

void onFrame() {
    const auto now = clock::now();
    if (now - g_summaryAt >= std::chrono::seconds(10)) {
        g_summaryAt = now;
        publish();
    }
    if (!g_on || !g_guest) return;
    // A loading screen: nothing to read, and what stands behind it is caught up first (the
    // host tells again how the world stands a few seconds after it ends).
    if (load_watch::loading()) {
        g_quietUntil = now + std::chrono::seconds(8);
        return;
    }
    if (const int loads = load_watch::loadsDone(); loads != g_loadsSeen) {
        g_loadsSeen = loads;
        g_last.clear();
        g_quietUntil = now + std::chrono::seconds(8);
    }
    if (now < g_quietUntil || now - g_lookAt < std::chrono::milliseconds(g_everyMs.load())) return;
    g_lookAt = now;
    guestLook(now);
}

void clear() {
    g_last.clear();
    g_cursor = 0;
    g_questCursor = 0;
    g_loadsSeen = -1;
    g_quietUntil = {};
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_answers.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::drift_check
