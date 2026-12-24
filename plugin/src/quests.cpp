#include "quests.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <deque>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "encounters.h"
#include "intro_skip.h"
#include "triggers.h"
#include "votes.h"

namespace wp::plugin::quests {
namespace {

using clock = std::chrono::steady_clock;

// RE::QuestFlag and RE::QUEST_OBJECTIVE_STATE, as plain numbers.
constexpr std::uint16_t kFlagCompleted = 0x0002;
constexpr int kObjDormant = 0, kObjDisplayed = 1, kObjCompleted = 2, kObjCompletedDisplayed = 3, kObjFailed = 4,
              kObjFailedDisplayed = 5;

std::atomic<bool> g_on{true}, g_objectives{true}, g_catchUp{true}, g_active{false}, g_installed{false};
std::mutex               g_skipMtx;
std::vector<std::string> g_skip;  // editor IDs, lower case; a trailing * matches the start

std::mutex          g_mtx;  // g_out, g_debug
std::vector<Change> g_out;
std::vector<std::string> g_debug;

// Game thread only.
struct Seen {
    std::uint16_t            stage = 0;
    std::uint16_t            flags = 0;
    std::vector<std::int8_t> objectives;  // state by position in the quest's list
};
std::vector<RE::TESQuest*>                   g_watched;   // the quests the party shares
std::unordered_map<std::uint32_t, Seen>      g_seen;
bool                                         g_baseline = false;  // g_seen holds how things stand now
// What our game is doing because the party told it to: not reported back (quest, change,
// value -> until when).
std::map<std::tuple<std::uint32_t, std::uint8_t, std::uint16_t>, clock::time_point> g_expect;
struct Todo {
    QuestProgress     q;
    std::string       who;
    clock::time_point at{};
};
std::deque<Todo> g_todo;
// A look at our XP a few seconds after the party moved one of our quests on: proof that
// the reward was paid here too.
struct XpLook {
    std::string       what;
    float             before = 0.f;
    clock::time_point at{};
};
std::vector<XpLook> g_xpLooks;
clock::time_point   g_objLookAt{}, g_summaryAt{};
std::uint32_t       g_ownQuest = 0;  // the quest of ours that last moved on by itself, and when
clock::time_point   g_ownAt{};
std::uint64_t g_reported = 0, g_heard = 0, g_applied = 0, g_already = 0, g_skipped = 0, g_unknown = 0;
float         g_xpGained = 0.f;
int           g_logs = 0, g_hudShown = 0, g_hudHeld = 0;
clock::time_point g_hudWindow{};

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

const char* editorId(RE::TESQuest* q) {
    const char* ed = q ? q->formEditorID.c_str() : nullptr;
    return ed ? ed : "";
}

std::string nameOf(RE::TESQuest* q) {
    if (!q) return "?";
    const auto name = RE::TESFullName::GetFullName(*q);
    const char* ed = editorId(q);
    if (!name.empty()) return std::format("'{}' ({}{:08X})", name, *ed ? std::string(ed) + " " : std::string(),
                                          q->GetFormID());
    return *ed ? std::format("{} ({:08X})", ed, q->GetFormID()) : std::format("{:08X}", q->GetFormID());
}

std::string shortName(RE::TESQuest* q) {
    const auto name = q ? RE::TESFullName::GetFullName(*q) : std::string_view{};
    if (!name.empty()) return std::string(name);
    const char* ed = editorId(q);
    return *ed ? std::string(ed) : std::string("a quest");
}

// The console wants a quest by editor ID, or by form ID starting with a letter in quotes.
std::string consoleId(RE::TESQuest* q) {
    const char* ed = editorId(q);
    if (*ed) return ed;
    const auto text = std::format("{:08X}", q->GetFormID());
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

bool skipped(RE::TESQuest* q) {
    const auto ed = lower(editorId(q));
    if (ed.empty()) return false;
    std::scoped_lock lock(g_skipMtx);
    for (const auto& s : g_skip) {
        if (s.empty()) continue;
        if (s.back() == '*') {
            if (ed.rfind(s.substr(0, s.size() - 1), 0) == 0) return true;
        } else if (ed == s) {
            return true;
        }
    }
    return false;
}

// A quest the player can see in the Pip-Boy: it has a name or objectives.
bool shared(RE::TESQuest* q) {
    if (!q || skipped(q)) return false;
    return !RE::TESFullName::GetFullName(*q).empty() || !q->objectives.empty();
}

// A random-encounter quest (RESceneKMK08 "Gene the reluctant dog vendor", REObjectCT03,
// RECampLC01, RETravel..., REAssault...). With encounter_sync only the host's game rolls
// these. One that runs in both games (encounters.h makes a guest's game run the host's) is
// shared like any quest; one that runs in one game only is not: moving a quest on by
// console in a game where it isn't running does nothing.
bool encounterQuest(RE::TESQuest* q) {
    return triggers::encountersHostOnly() && encounters::isEncounterQuestId(editorId(q));
}
// Guest: an encounter quest that is ours alone (not the host's running here too).
bool encounterNotShared(RE::TESQuest* q) {
    return encounterQuest(q) && triggers::guestNow() && !encounters::mirrored(q->GetFormID());
}

bool isDone(int s) { return s == kObjCompleted || s == kObjCompletedDisplayed; }
bool isFailed(int s) { return s == kObjFailed || s == kObjFailedDisplayed; }

Seen look(RE::TESQuest* q) {
    Seen s;
    s.stage = q->currentStage;
    s.flags = q->data.flags;
    if (g_objectives) {
        s.objectives.reserve(q->objectives.size());
        for (auto* o : q->objectives) s.objectives.push_back(o ? static_cast<std::int8_t>(o->state) : 0);
    }
    return s;
}

void noteAll() {
    g_seen.clear();
    for (auto* q : g_watched) g_seen.emplace(q->GetFormID(), look(q));
    g_baseline = true;
}

bool expected(std::uint32_t quest, QuestChange what, std::uint16_t value) {
    const auto it = g_expect.find({quest, static_cast<std::uint8_t>(what), value});
    return it != g_expect.end() && clock::now() < it->second;
}

void expect(std::uint32_t quest, QuestChange what, std::uint16_t value) {
    g_expect[{quest, static_cast<std::uint8_t>(what), value}] = clock::now() + std::chrono::seconds(20);
}

void report(RE::TESQuest* q, QuestChange what, std::uint16_t value, const char* text) {
    if (encounterNotShared(q)) {
        if (g_logs < 400) {
            ++g_logs;
            LOG_W(Sync, "encounters: our own game moved random-encounter quest {} on ({} {}), and it is not one the "
                        "host's game runs (it started before we joined, or by a way that is not held yet); the "
                        "others don't see it, not shared",
                  nameOf(q), text, value);
        }
        return;
    }
    if (expected(q->GetFormID(), what, value)) {
        LOG_D(Sync, "quests: {} {} {}: the party's doing, not reported back", nameOf(q), text, value);
        return;
    }
    ++g_reported;
    g_ownQuest = q->GetFormID();
    g_ownAt = clock::now();
    if (g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "quests: our game: {} {} {}; the whole party gets it", nameOf(q), text, value);
    }
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 2048) g_out.push_back({q->GetFormID(), what, value});
}

// What changed in our own game since the last look.
void compare(bool objectivesToo) {
    for (auto* q : g_watched) {
        auto& was = g_seen[q->GetFormID()];
        const std::uint16_t stage = q->currentStage;
        const std::uint16_t flags = q->data.flags;
        if (stage != was.stage) {
            // A stage below the last one is a quest that started over (a radiant quest):
            // nothing to share until it sets a stage again.
            if (stage > was.stage) report(q, QuestChange::Stage, stage, "stage");
            was.stage = stage;
        }
        if ((flags & kFlagCompleted) && !(was.flags & kFlagCompleted)) report(q, QuestChange::Completed, 0, "completed");
        was.flags = flags;
        if (!objectivesToo || !g_objectives) continue;
        const auto n = q->objectives.size();
        if (was.objectives.size() != n) was.objectives.resize(n, 0);
        for (std::uint32_t i = 0; i < n; ++i) {
            auto* o = q->objectives[i];
            if (!o) continue;
            const int now = static_cast<int>(o->state), before = was.objectives[i];
            if (now == before) continue;
            if (isDone(now) && !isDone(before)) report(q, QuestChange::ObjectiveDone, o->index, "objective done");
            else if (isFailed(now) && !isFailed(before)) report(q, QuestChange::ObjectiveFailed, o->index, "objective failed");
            else if (now == kObjDisplayed && before == kObjDormant)
                report(q, QuestChange::ObjectiveShown, o->index, "objective shown");
            was.objectives[i] = static_cast<std::int8_t>(now);
        }
    }
}

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

class NoopCallback final : public RE::BSScript::IStackCallbackFunctor {
public:
    void operator()(RE::BSScript::Variable) override {}
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}
};

// One of the quest's own script functions (Quest.SetObjectiveCompleted ...). False when
// the VM refused it.
template <class... Args>
bool callQuest(RE::TESQuest* q, const char* fn, Args... args) {
    auto v = vm();
    if (!v || !q) return false;
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(static_cast<std::uint32_t>(RE::TESQuest::TYPE_ID), q);
    if (h == handles.EmptyHandle()) return false;
    return v->DispatchMethodCall(h, "Quest", fn,
                                 RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{new NoopCallback}, args...);
}

RE::BGSQuestObjective* objective(RE::TESQuest* q, std::uint16_t index) {
    for (auto* o : q->objectives)
        if (o && o->index == index) return o;
    return nullptr;
}

float ourXp() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avs = RE::ActorValue::GetSingleton();
    return player && avs && avs->experience ? player->GetActorValue(*avs->experience) : 0.f;
}

void showHud(const std::string& text) {
    const auto now = clock::now();
    if (now - g_hudWindow > std::chrono::seconds(8)) {
        g_hudWindow = now;
        g_hudShown = 0;
    }
    if (g_hudShown >= 2) {
        ++g_hudHeld;
        return;
    }
    ++g_hudShown;
    RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
}

void run(const Todo& t) {
    const auto& p = t.q;
    auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(p.quest);
    const std::string from = t.who.empty() ? std::string("the party (earlier this session)") : t.who;
    if (!q) {
        ++g_unknown;
        LOG_W(Sync, "quests: {} moved quest {:08X} on, which our game doesn't have; skipped", from, p.quest);
        return;
    }
    if (skipped(q)) {
        ++g_skipped;
        LOG_I(Sync, "quests: {} moved {} on; it is in quest_skip, left alone", from, nameOf(q));
        return;
    }
    if (encounterNotShared(q)) {
        ++g_skipped;
        LOG_D(Sync, "quests: {} moved random-encounter quest {} on; it doesn't run in our game, left alone", from,
              nameOf(q));
        return;
    }
    if (p.late && !g_catchUp) {
        ++g_skipped;
        LOG_D(Sync, "quests: {} moved {} on before we joined; quest_catch_up 0, left alone", from, nameOf(q));
        return;
    }
    const bool completesNow = p.what == QuestChange::Completed;
    std::string done;
    switch (p.what) {
        case QuestChange::Stage: {
            const std::uint16_t ours = q->currentStage;
            if (ours >= p.value) {
                ++g_already;
                LOG_I(Sync, "quests: {} set {} to stage {}; ours is at {} already, left alone", from, nameOf(q), p.value,
                      ours);
                return;
            }
            expect(p.quest, QuestChange::Stage, p.value);
            votes::allow(p.quest, p.value);  // the party's record: never held for a vote
            intro_skip::runConsole(std::format("setstage {} {}", consoleId(q), p.value));
            done = std::format("stage {} (ours was {})", p.value, ours);
            break;
        }
        case QuestChange::ObjectiveShown:
        case QuestChange::ObjectiveDone:
        case QuestChange::ObjectiveFailed: {
            auto* o = objective(q, p.value);
            if (!o) {
                ++g_unknown;
                LOG_W(Sync, "quests: {}: {} has no objective {} in our game; skipped", from, nameOf(q), p.value);
                return;
            }
            const int state = static_cast<int>(o->state);
            const bool have = p.what == QuestChange::ObjectiveDone     ? isDone(state)
                              : p.what == QuestChange::ObjectiveFailed ? isFailed(state)
                                                                       : state != kObjDormant;
            if (have) {
                ++g_already;
                LOG_D(Sync, "quests: {}: {} objective {} is like that here already (state {})", from, nameOf(q), p.value,
                      state);
                return;
            }
            expect(p.quest, p.what, p.value);
            const char* fn = p.what == QuestChange::ObjectiveDone     ? "SetObjectiveCompleted"
                             : p.what == QuestChange::ObjectiveFailed ? "SetObjectiveFailed"
                                                                      : "SetObjectiveDisplayed";
            const int index = p.value;
            const bool ok = p.what == QuestChange::ObjectiveShown ? callQuest(q, fn, index, true, false)
                                                                   : callQuest(q, fn, index, true);
            if (!ok) {
                // The console has the same commands for a quest the VM refused.
                const char* cmd = p.what == QuestChange::ObjectiveDone     ? "setobjectivecompleted"
                                  : p.what == QuestChange::ObjectiveFailed ? "setobjectivefailed"
                                                                           : "setobjectivedisplayed";
                LOG_I(Sync, "quests: the Papyrus VM refused {} on {}; using the console", fn, nameOf(q));
                intro_skip::runConsole(std::format("{} {} {} 1", cmd, consoleId(q), p.value));
            }
            done = std::format("objective {} {}", p.value,
                               p.what == QuestChange::ObjectiveDone     ? "done"
                               : p.what == QuestChange::ObjectiveFailed ? "failed"
                                                                        : "shown");
            break;
        }
        case QuestChange::Completed: {
            if (q->data.flags & kFlagCompleted) {
                ++g_already;
                LOG_D(Sync, "quests: {} completed {}; ours is completed already", from, nameOf(q));
                return;
            }
            expect(p.quest, QuestChange::Completed, 0);
            if (!callQuest(q, "CompleteQuest")) {
                LOG_I(Sync, "quests: the Papyrus VM refused CompleteQuest on {}; using the console", nameOf(q));
                intro_skip::runConsole(std::format("completequest {}", consoleId(q)));
            }
            done = "completed";
            break;
        }
    }
    ++g_applied;
    LOG_I(Sync, "quests: {} moved {} on: {} here too{}", from, nameOf(q), done, p.late ? " (catching up)" : "");
    g_xpLooks.push_back({std::format("{} {}", nameOf(q), done), ourXp(), clock::now() + std::chrono::seconds(4)});
    if (!p.late && (p.what == QuestChange::Stage || completesNow)) {
        showHud(completesNow ? std::format("{} completed {} for the party", t.who.empty() ? "The party" : t.who,
                                           shortName(q))
                             : std::format("Quest updated by {}: {}", t.who.empty() ? "the party" : t.who, shortName(q)));
    } else if (p.late) {
        ++g_hudHeld;
    }
}

void publish() {
    std::scoped_lock lock(g_mtx);
    g_debug = {std::format("quests: quest_sync {}; {} quests shared; {} changes of ours reported, {} heard, {} done here, "
                           "{} we had already, {} skipped, {} unknown here; our XP +{:.0f} right after them",
                           g_on.load(), g_watched.size(), g_reported, g_heard, g_applied, g_already, g_skipped, g_unknown,
                           g_xpGained)};
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.questSync;
    g_objectives = s.questObjectives;
    g_catchUp = s.questCatchUp;
    std::vector<std::string> skip;
    for (const auto& e : s.questSkip) skip.push_back(lower(e));
    std::scoped_lock lock(g_skipMtx);
    g_skip = std::move(skip);
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "quests: quest_sync 0; each player's quests stay their own");
        return;
    }
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) {
        LOG_W(Sync, "quests: no game data; quests are NOT shared");
        g_on = false;
        return;
    }
    std::size_t all = 0, skip = 0;
    for (auto* q : data->GetFormArray<RE::TESQuest>()) {
        if (!q) continue;
        ++all;
        if (skipped(q)) ++skip;
        if (shared(q)) g_watched.push_back(q);
    }
    LOG_I(Sync, "quests: {} of the game's {} quests are shared by the party ({} in quest_skip; the rest have no name or "
                "objectives); objectives {}, catch-up for late joiners {}",
          g_watched.size(), all, skip, g_objectives.load(), g_catchUp.load());
    publish();
}

std::vector<Change> take() {
    g_active = g_on.load();
    std::vector<Change> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const QuestProgress& q, const std::string& who) {
    if (!g_on || !q.quest) return;
    ++g_heard;
    // Completing a whole quest waits a moment: the stage that completes it usually comes
    // first and its script does the completing (and pays) by itself.
    const auto delay = q.what == QuestChange::Completed ? std::chrono::seconds(3) : std::chrono::seconds(0);
    if (g_todo.size() < 8192) g_todo.push_back({q, who, clock::now() + delay});
}

void onFrame() {
    if (!g_on) return;
    if (!g_active) {
        g_baseline = false;
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;  // loading, main menu
    const auto now = clock::now();
    if (!g_baseline) {
        noteAll();
        LOG_I(Sync, "quests: noted how our {} shared quests stand; changes from now on are shared", g_watched.size());
        g_objLookAt = now;
    }
    // What the party told us, in order (a few per frame: each one may start scripts).
    int ran = 0;
    while (!g_todo.empty() && ran < 4) {
        auto& t = g_todo.front();
        if (now < t.at) {
            // Only the completion at the front waits; everything behind it waits with it to keep the order.
            break;
        }
        const Todo todo = std::move(t);
        g_todo.pop_front();
        run(todo);
        ++ran;
    }
    const bool objectivesToo = now >= g_objLookAt;
    if (objectivesToo) g_objLookAt = now + std::chrono::milliseconds(200);
    compare(objectivesToo);

    for (auto it = g_xpLooks.begin(); it != g_xpLooks.end();) {
        if (now < it->at) {
            ++it;
            continue;
        }
        const float gained = ourXp() - it->before;
        if (gained > 0.5f) g_xpGained += gained;
        LOG_I(Sync, "quests: {}: our XP {:.0f} -> {:.0f}{}", it->what, it->before, it->before + gained,
              gained > 0.5f ? std::format(" (+{:.0f})", gained) : std::string(" (no XP for this one)"));
        it = g_xpLooks.erase(it);
    }
    if (g_hudHeld > 0 && now - g_hudWindow > std::chrono::seconds(8)) {
        RE::SendHUDMessage::ShowHUDMessage(
            std::format("{} more quest updates from the party", g_hudHeld).c_str(), nullptr, false, true);
        g_hudHeld = 0;
        g_hudWindow = now;
        g_hudShown = 1;
    }
    for (auto it = g_expect.begin(); it != g_expect.end();)
        it = now >= it->second ? g_expect.erase(it) : std::next(it);
    if (now - g_summaryAt > std::chrono::seconds(60)) {
        g_summaryAt = now;
        publish();
        LOG_D(Sync, "quests: so far {} of ours reported, {} heard, {} done here, {} had already, {} skipped", g_reported,
              g_heard, g_applied, g_already, g_skipped);
    }
}

void afterLoad() { g_baseline = false; }

std::uint32_t ownChange(std::chrono::milliseconds within) {
    return g_ownQuest && clock::now() - g_ownAt < within ? g_ownQuest : 0u;
}

void clear() {
    g_active = false;
    g_baseline = false;
    g_todo.clear();
    g_expect.clear();
    g_xpLooks.clear();
    g_ownQuest = 0;
    g_hudHeld = 0;
    publish();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

std::vector<Standing> standings() {
    std::vector<Standing> out;
    // Before the first look of a session nothing is known to be the same yet.
    if (!g_on || !g_baseline) return out;
    out.reserve(g_watched.size());
    for (auto* q : g_watched) {
        if (encounterNotShared(q)) continue;
        out.push_back({q->GetFormID(), q->currentStage, (q->data.flags & kFlagCompleted) != 0});
    }
    return out;
}

bool standing(std::uint32_t quest, Standing& out) {
    if (!g_on || !g_baseline) return false;
    auto* form = RE::TESForm::GetFormByID(quest);
    auto* q = form ? form->As<RE::TESQuest>() : nullptr;
    if (!q || std::find(g_watched.begin(), g_watched.end(), q) == g_watched.end() || encounterQuest(q)) return false;
    out = {quest, q->currentStage, (q->data.flags & kFlagCompleted) != 0};
    return true;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::quests
