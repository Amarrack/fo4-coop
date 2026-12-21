#include "radio.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "main_thread.h"
#include "rtti_peek.h"

namespace wp::plugin::radio {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

// BGSSceneAction's virtual functions (CommonLibF4's BGSSceneAction.h).
constexpr std::size_t kStartActionSlot = 0x12;  // StartAction(BGSScene*)
constexpr std::size_t kEndActionSlot = 0x13;    // EndAction(BGSScene*)

// TOPIC_INFO_DATA flags and TESTopicInfo's "info group" form flag.
constexpr std::uint16_t kRandom = 0x2, kSayOnce = 0x4, kRandomEnd = 0x20;
constexpr std::uint32_t kInfoGroupFlag = 1u << 6;

constexpr auto kPickFresh = seconds(8);          // a host line older than this is not used any more
constexpr auto kLiveAfter = milliseconds(250);   // a line still playing this long after it started is heard
constexpr auto kLiveHold = seconds(30);          // a station heard this recently still counts as listened to
constexpr auto kInStepWait = milliseconds(1000); // our action should start within this of the host's news
constexpr auto kHoldMax = seconds(10);           // lines held back at most this long
constexpr auto kRestartGap = seconds(10);        // one scene is started over at most this often
constexpr auto kStopWait = seconds(3);           // a stopped scene should be over within this
constexpr auto kStartCheck = seconds(2);         // a started scene should be playing within this
constexpr int  kStartTries = 6;                  // Start asked this often before we give up on a scene

// BGSScene: niFlags bit "active" (BOOL_BITS::kActive) and flags bit "stop quest on end".
constexpr std::uint32_t kSceneActive = 0x1;
constexpr std::uint32_t kSceneStopsQuest = 1u << 1;

using action_t = void (*)(RE::BGSSceneActionRadio*, RE::BGSScene*);

std::atomic<bool> g_on{true}, g_restartOn{true}, g_guest{false}, g_host{false}, g_installed{false};
std::atomic<action_t> g_origStart{nullptr}, g_origEnd{nullptr};

std::mutex             g_mtx;  // g_out
std::vector<RadioLine> g_out;

// Everything below is guarded by g_state. The game starts and ends radio actions on its
// worker threads (several at once: the Dec 21 guest log has them on 6 threads), while
// apply/onFrame run on the game thread. Unguarded, the maps below were changed from
// two threads at once, which corrupted the heap: the guest crashed in Sanctuary running
// a freed callback whose memory one of g_holds' freed nodes still pointed into.
// Never held while calling into the game's scene code or the Papyrus VM (lock order).
// g_mtx (g_out) may be taken while g_state is held, never the other way round.
std::recursive_mutex g_state;

// The lines of one topic we changed so the game plays the line we want: what they were.
struct Saved {
    RE::TESTopicInfo*      info = nullptr;
    std::uint16_t          flags = 0;
    bool                   said = false;
    RE::TESConditionItem*  conditions = nullptr;
};
struct Hold {
    std::vector<Saved>     saved;
    RE::TESTopicInfo*      wanted = nullptr;
    const void*            action = nullptr;
    clock::time_point      until{};
    bool                   host = false;
};
std::unordered_map<std::uint32_t, Hold> g_holds;  // by topic

struct Pick {  // guest: the host's latest line of a topic
    RadioLine         line;
    clock::time_point at{};
    bool              used = false;
};
std::unordered_map<std::uint32_t, Pick> g_picks;  // by topic

struct Running {  // a radio action of our game that started and hasn't ended
    std::uint32_t     scene = 0, topic = 0, quest = 0;
    std::uint32_t     info = 0;   // the line we made it play (0: the game's own pick)
    std::uint16_t     phase = 0;
    clock::time_point at{};
    bool              live = false;  // still playing kLiveAfter after it started: someone hears it
};
std::unordered_map<const void*, Running> g_running;
std::unordered_map<std::uint32_t, clock::time_point> g_liveAt;      // by station (quest): last heard
std::unordered_map<std::uint32_t, clock::time_point> g_restartedAt;  // by scene

struct Expect {  // guest: a line the host hears, which our game should start too, very soon
    RadioLine         line;
    clock::time_point by{};
};
std::vector<Expect> g_expect;

// Guest: a scene we stopped to start over. Dec 21 test: Stop then Start (made from Stop's
// Papyrus callback) left Diamond City Radio silent for the rest of the session: the
// scene was still ending when Start came, so the game ignored it, and nothing started
// the station again. Now Start is made only once the scene is over, and asked again
// until the scene (or another scene of its station) plays.
struct Restarting {
    std::uint32_t     scene = 0, quest = 0;
    bool              stopped = false;   // Stop's callback came (or we stopped waiting for it)
    bool              starting = false;  // Start was asked for
    bool              playing = false;   // a radio action of it (or of its station) started since
    int               tries = 0;
    clock::time_point since{}, next{};
};
std::unordered_map<std::uint32_t, Restarting> g_restarting;  // by scene
std::uint64_t g_restartOk = 0, g_restartFailed = 0;
std::atomic<int> g_playLogs{0};

std::mt19937  g_rng{std::random_device{}()};
std::uint64_t g_started = 0, g_silent = 0, g_live = 0, g_sent = 0, g_heard = 0, g_heardLive = 0, g_forced = 0,
              g_confirmed = 0, g_unconfirmed = 0, g_inStep = 0, g_restarts = 0, g_ownPicks = 0, g_notHere = 0;
clock::time_point g_summaryAt{};
std::atomic<int> g_logs{0};

bool logMore() { return g_logs.fetch_add(1, std::memory_order_relaxed) < 300; }

// Scene calls asked for while g_state was held; made once it is let go.
struct SceneCall {
    std::uint32_t         scene = 0;
    const char*           fn = "";
    std::function<void()> then;
};
std::vector<SceneCall> g_calls;  // g_state

std::uint16_t& flagsOf(RE::TESTopicInfo* info) {
    // TOPIC_INFO_DATA::flags is a 16-bit enum set (static_assert in TOPIC_INFO_DATA.h).
    return *reinterpret_cast<std::uint16_t*>(&info->data.flags);
}

std::uint32_t idOf(const RE::BGSScene* scene) {
    return scene ? reinterpret_cast<const RE::TESForm*>(scene)->GetFormID() : 0u;
}

const char* edidOf(RE::TESTopic* t) {
    const char* s = t ? t->formEditorID.c_str() : nullptr;
    return s ? s : "";
}

std::string sceneName(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    const char* ed = form ? form->GetFormEditorID() : nullptr;
    return ed && *ed ? std::format("{:08X} {}", id, ed) : std::format("{:08X}", id);
}

// The lines of a topic, as the game holds them.
std::vector<RE::TESTopicInfo*> linesOf(RE::TESTopic* t) {
    std::vector<RE::TESTopicInfo*> out;
    if (!t || !t->topicInfos || t->numTopicInfos == 0 || t->numTopicInfos > 4096) return out;
    out.reserve(t->numTopicInfos);
    for (std::uint32_t i = 0; i < t->numTopicInfos; ++i)
        if (t->topicInfos[i]) out.push_back(t->topicInfos[i]);
    return out;
}

bool usable(RE::TESTopicInfo* info, RE::TESObjectREFR* subject) {
    if ((flagsOf(info) & kSayOnce) && info->saidOnce) return false;
    // Radio lines test quest script variables, globals and quest stages (checked in
    // Fallout4.esm: no condition of a radio line looks at who runs it), so our own
    // character stands in for the radio as the one the conditions run on.
    return !info->objConditions || info->objConditions.IsTrue(subject, subject);
}

// Host: the line our game would pick for this topic now, picked by us. Null when there is
// nothing to pick (no lines, info groups, nothing whose conditions hold).
RE::TESTopicInfo* choose(RE::TESTopic* topic) {
    const auto lines = linesOf(topic);
    if (lines.empty()) return nullptr;
    for (auto* l : lines)
        if (l->GetFormFlags() & kInfoGroupFlag) return nullptr;  // grouped lines: leave the game to it
    auto* player = RE::PlayerCharacter::GetSingleton();
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!usable(lines[i], player)) continue;
        if (!(flagsOf(lines[i]) & kRandom)) return lines[i];
        // A run of random lines (up to the one flagged "random end"): any usable one.
        std::vector<RE::TESTopicInfo*> pool;
        for (std::size_t j = i; j < lines.size(); ++j) {
            const auto f = flagsOf(lines[j]);
            if (!(f & kRandom)) break;
            if (usable(lines[j], player)) pool.push_back(lines[j]);
            if (f & kRandomEnd) break;
        }
        if (pool.empty()) return nullptr;
        return pool[std::uniform_int_distribution<std::size_t>(0, pool.size() - 1)(g_rng)];
    }
    return nullptr;
}

void release(std::uint32_t topicId, const char* why) {
    auto it = g_holds.find(topicId);
    if (it == g_holds.end()) return;
    auto& h = it->second;
    const bool picked = h.wanted && h.wanted->saidOnce;
    if (picked) ++g_confirmed;
    else ++g_unconfirmed;
    // Most lines belong to stations nobody listens to (they start and end in one frame):
    // only a line the game did not take is worth a log line.
    if (!picked && logMore())
        LOG_I(Sync, "radio: topic {:08X}: line {:08X} NOT seen played ({}); {} lines put back", topicId,
              h.wanted ? h.wanted->GetFormID() : 0u, why, h.saved.size());
    for (auto& s : h.saved) {
        flagsOf(s.info) = s.flags;
        s.info->saidOnce = s.said;
        s.info->objConditions.head = s.conditions;
    }
    g_holds.erase(it);
}

// Makes the game play `wanted` the next time it picks a line of `topic`: every other line
// is "said once, already said" for the moment, and `wanted` gets no conditions (a guest's
// song history is not the host's). Its own "say once, not said yet" is how we see that the
// game took it: then everything is put back.
bool hold(RE::TESTopic* topic, RE::TESTopicInfo* wanted, const void* action, bool host) {
    if (!topic || !wanted) return false;
    const auto id = topic->GetFormID();
    if (g_holds.contains(id)) {
        if (logMore()) LOG_D(Sync, "radio: topic {:08X} already held for a line; this one left to the game", id);
        return false;
    }
    const auto lines = linesOf(topic);
    bool found = false;
    for (auto* l : lines) found = found || l == wanted;
    if (!found) {
        if (logMore())
            LOG_W(Sync, "radio: line {:08X} is not one of topic {:08X}'s {} lines here; left to the game",
                  wanted->GetFormID(), id, lines.size());
        return false;
    }
    Hold h;
    h.wanted = wanted;
    h.action = action;
    h.host = host;
    h.until = clock::now() + kHoldMax;
    for (auto* l : lines) {
        h.saved.push_back(Saved{l, flagsOf(l), l->saidOnce, l->objConditions.head});
        flagsOf(l) = static_cast<std::uint16_t>(flagsOf(l) | kSayOnce);
        if (l == wanted) {
            l->saidOnce = false;
            l->objConditions.head = nullptr;
        } else {
            l->saidOnce = true;
        }
    }
    g_holds.emplace(id, std::move(h));
    ++g_forced;
    return true;
}

// Papyrus Scene.Stop / Scene.Start on one of our scenes.
RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

class AfterCall final : public RE::BSScript::IStackCallbackFunctor {
public:
    explicit AfterCall(std::function<void()> then) : then_(std::move(then)) {}
    void operator()(RE::BSScript::Variable) override {
        if (then_) main_thread::post(std::move(then_));
    }
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}

private:
    std::function<void()> then_;
};

bool callScene(std::uint32_t sceneId, const char* fn, std::function<void()> then = {}) {
    auto v = vm();
    auto* form = sceneId ? RE::TESForm::GetFormByID(sceneId) : nullptr;
    if (!v || !form || form->GetFormType() != RE::ENUM_FORM_ID::kSCEN) return false;
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(static_cast<std::uint32_t>(RE::BSScript::kScene), form);
    if (h == handles.EmptyHandle()) return false;
    return v->DispatchMethodCall(h, "Scene", fn,
                                 RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{new AfterCall(std::move(then))});
}

// A station (quest) someone hears here now, or heard a moment ago (between two lines).
bool heardHere(std::uint32_t quest, clock::time_point now) {
    if (!quest) return false;
    auto it = g_liveAt.find(quest);
    return it != g_liveAt.end() && now - it->second < kLiveHold;
}

std::uint32_t questOf(std::uint32_t topicId) {
    auto* topic = topicId ? RE::TESForm::GetFormByID<RE::TESTopic>(topicId) : nullptr;
    return topic && topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u;
}

// Guest: our game is not playing the host's line in step: start the scene over, so its
// first radio action plays the host's line now.
void restart(const RadioLine& line, const char* why) {
    const auto now = clock::now();
    auto& last = g_restartedAt[line.scene];
    if (last != clock::time_point{} && now - last < kRestartGap) {
        if (logMore())
            LOG_I(Sync, "radio: scene {} not started over ({}): it was a moment ago", sceneName(line.scene), why);
        return;
    }
    last = now;
    ++g_restarts;
    // When it starts again, its first action plays the host's line.
    g_picks[line.topic] = Pick{line, now, false};
    // Any other radio scene of the same station playing here stops: one voice per station.
    const std::uint32_t quest = questOf(line.topic);
    std::vector<std::uint32_t> others;
    for (const auto& [a, r] : g_running)
        if (quest && r.quest == quest && r.scene != line.scene &&
            std::find(others.begin(), others.end(), r.scene) == others.end())
            others.push_back(r.scene);
    for (auto s : others) g_calls.push_back({s, "Stop", {}});
    const auto sceneId = line.scene;
    g_restarting[sceneId] = Restarting{sceneId, quest, false, false, false, 0, now, now + kStopWait};
    g_calls.push_back({sceneId, "Stop", [sceneId] {
                           std::scoped_lock state(g_state);
                           auto it = g_restarting.find(sceneId);
                           if (it != g_restarting.end()) it->second.stopped = true;
                       }});
    LOG_I(Sync, "radio: scene {} started over to play the host's line {:08X} in step ({}){}", sceneName(line.scene),
          line.info, why, others.empty() ? "" : std::format("; {} other scene(s) of the station stopped", others.size()));
}

// May this scene be stopped and started again here? Not one that ends its quest when it
// ends (that would stop the whole station), and not one we are still starting again.
bool restartable(std::uint32_t sceneId, std::string& why) {
    if (!g_restartOn) {
        why = "radio_restart = 0";
        return false;
    }
    if (g_restarting.contains(sceneId)) {
        why = "it is still being started again";
        return false;
    }
    auto* scene = sceneId ? RE::TESForm::GetFormByID<RE::BGSScene>(sceneId) : nullptr;
    if (!scene) {
        why = "no such scene here";
        return false;
    }
    if (scene->flags & kSceneStopsQuest) {
        why = "the scene stops its station when it ends";
        return false;
    }
    return true;
}

bool sceneActive(std::uint32_t sceneId) {
    auto* scene = sceneId ? RE::TESForm::GetFormByID<RE::BGSScene>(sceneId) : nullptr;
    return scene && (scene->niFlags.flags & kSceneActive) != 0;
}

// Guest, every frame: scenes we stopped get started again, and are watched until they play.
void tendRestartsLocked(clock::time_point now) {
    for (auto it = g_restarting.begin(); it != g_restarting.end();) {
        auto& r = it->second;
        const auto name = sceneName(r.scene);
        if (r.playing) {
            ++g_restartOk;
            LOG_I(Sync, "radio: scene {} plays again after being started over ({} Start call(s), {} ms)", name, r.tries,
                  std::chrono::duration_cast<milliseconds>(now - r.since).count());
            it = g_restarting.erase(it);
            continue;
        }
        if (!r.starting) {
            // Start only once the scene is over: a Start while it is still ending is ignored.
            const bool over = !sceneActive(r.scene);
            if (!(r.stopped && over) && now < r.next) {
                ++it;
                continue;
            }
            if (!over)
                LOG_W(Sync, "radio: scene {} still active {} ms after Stop (callback {}); starting it anyway", name,
                      std::chrono::duration_cast<milliseconds>(now - r.since).count(), r.stopped ? "came" : "never came");
            r.starting = true;
        } else if (now < r.next) {
            ++it;
            continue;
        } else if (sceneActive(r.scene)) {
            // Active but no radio action yet (it may begin with a pause): give it time.
            if (now - r.since < seconds(20)) {
                r.next = now + kStartCheck;
                ++it;
                continue;
            }
        }
        if (r.tries >= kStartTries) {
            ++g_restartFailed;
            LOG_E(Sync, "radio: scene {} did NOT play again after {} Start calls; the station may be silent here "
                  "(active {}, quest {:08X})", name, r.tries, sceneActive(r.scene), r.quest);
            it = g_restarting.erase(it);
            continue;
        }
        ++r.tries;
        r.next = now + kStartCheck;
        // ForceStart after the first try: it also pulls the radio out of any other scene.
        g_calls.push_back({r.scene, r.tries == 1 ? "Start" : "ForceStart", {}});
        if (r.tries > 1)
            LOG_W(Sync, "radio: scene {} not playing {} ms after Start; asking again (try {})", name,
                  std::chrono::duration_cast<milliseconds>(now - r.since).count(), r.tries);
        ++it;
    }
}

// Makes the scene calls restart() asked for. Called with g_state NOT held.
void flushCalls() {
    std::vector<SceneCall> calls;
    {
        std::scoped_lock lock(g_state);
        calls.swap(g_calls);
    }
    for (auto& c : calls) {
        const auto scene = c.scene;
        const char* fn = c.fn;
        if (callScene(scene, fn, std::move(c.then))) continue;
        LOG_W(Sync, "radio: scene {}: {} REFUSED by the game", sceneName(scene), fn);
        if (std::strcmp(fn, "Stop") == 0) {
            // Nothing was stopped: nothing to start again.
            std::scoped_lock lock(g_state);
            g_restarting.erase(scene);
        }
    }
}

// Guest: what our game plays of this station, against a line the host hears now.
// Returns true when that is settled (in step, started over, or left for the next song);
// false when our game may still start the host's line by itself in a moment.
bool settle(const RadioLine& line, bool final) {
    const auto now = clock::now();
    const auto quest = questOf(line.topic);
    // A station nobody hears here (its lines start and end in the same frame, Dec 21 logs:
    // the relay towers' distress calls play all the time): nothing to put in step.
    if (!heardHere(quest, now)) {
        ++g_notHere;
        return true;
    }
    bool busy = false;  // our station plays something else, heard, right now
    for (const auto& [a, r] : g_running) {
        if (r.quest != quest) continue;
        if (r.scene == line.scene && r.topic == line.topic && r.info == line.info) {
            ++g_inStep;
            if (logMore())
                LOG_I(Sync, "radio: scene {} phase {}: the host's line {:08X} plays here too, in step (ours started "
                      "{} ms after the host's)", sceneName(line.scene), line.phase, line.info,
                      std::chrono::duration_cast<milliseconds>(r.at - (now - milliseconds(line.liveMs))).count());
            return true;
        }
        if (r.live || now - r.at >= kLiveAfter) busy = true;
    }
    if (!busy && !final) return false;
    std::string whyNot;
    if (line.phase == 0 && !restartable(line.scene, whyNot)) {
        if (logMore())
            LOG_I(Sync, "radio: host's scene {} line {:08X} not playing here; not started over ({})",
                  sceneName(line.scene), line.info, whyNot);
    } else if (line.phase == 0) {
        restart(line, busy ? "ours was playing another line" : "ours did not start it");
    } else if (logMore()) {
        LOG_I(Sync, "radio: host's scene {} phase {} line {:08X} not playing here; in step from the station's next "
              "song", sceneName(line.scene), line.phase, line.info);
    }
    return true;
}

void startThunk(RE::BGSSceneActionRadio* self, RE::BGSScene* scene) {
    const auto orig = g_origStart.load();
    auto* topic = (self && g_on) ? self->topic : nullptr;
    if (!topic || !(g_guest || g_host)) {
        if (orig) orig(self, scene);
        return;
    }
    const auto now = clock::now();
    const auto sceneId = idOf(scene), topicId = topic->GetFormID();
    const std::uint32_t quest = topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u;
    RE::TESTopicInfo* forced = nullptr;
    {
        std::scoped_lock state(g_state);
        ++g_started;
        const bool heard = heardHere(quest, now);
        if (g_host) {
            // Every line is chosen here (we cannot tell yet whether anyone hears it), but
            // only a heard station's lines go to the guests as they start; a line of a
            // station nobody heard yet goes once it has played kLiveAfter (onFrame).
            auto* pick = choose(topic);
            if (pick && hold(topic, pick, self, true)) forced = pick;
            if (heard) {
                const RadioLine line{sceneId, topicId, forced ? forced->GetFormID() : 0u, self->startPhase, 0};
                {
                    std::scoped_lock lock(g_mtx);
                    if (g_out.size() < 256) g_out.push_back(line);
                }
                if (logMore())
                    LOG_I(Sync, "radio: our scene {} phase {} topic {:08X} {}: line {:08X}{}; the guests play it too",
                          sceneName(sceneId), self->startPhase, topicId, edidOf(topic), line.info,
                          forced ? "" : " (left to the game: nothing to choose)");
            }
        } else {
            auto it = g_picks.find(topicId);
            if (it != g_picks.end() && !it->second.used && it->second.line.info && it->second.line.scene == sceneId &&
                now - it->second.at < kPickFresh) {
                auto* info = RE::TESForm::GetFormByID<RE::TESTopicInfo>(it->second.line.info);
                if (info && hold(topic, info, self, false)) forced = info;
                it->second.used = true;
                if (logMore())
                    LOG_I(Sync, "radio: our scene {} phase {} topic {:08X}: the host's line {:08X} {}",
                          sceneName(sceneId), self->startPhase, topicId, it->second.line.info,
                          forced ? "is played" : "could NOT be played (not found here)");
            } else {
                ++g_ownPicks;
                if (heard && logMore())
                    LOG_D(Sync, "radio: our scene {} phase {} topic {:08X}: no line from the host for it; the game "
                          "picks", sceneName(sceneId), self->startPhase, topicId);
            }
        }
        if (!g_restarting.empty())
            for (auto& [id, r] : g_restarting)
                if (r.starting && (id == sceneId || (quest && r.quest == quest))) r.playing = true;
        g_running[self] = Running{sceneId, topicId, quest, forced ? forced->GetFormID() : 0u, self->startPhase, now};
    }
    if (orig) orig(self, scene);
    // The game may have picked the line already.
    std::scoped_lock state(g_state);
    if (forced && forced->saidOnce) release(topicId, "picked as the action started");
}

void endThunk(RE::BGSSceneActionRadio* self, RE::BGSScene* scene) {
    if (const auto orig = g_origEnd.load()) orig(self, scene);
    if (!self) return;
    std::scoped_lock state(g_state);
    auto run = g_running.find(self);
    if (run != g_running.end()) {
        const auto now = clock::now();
        if (run->second.live || now - run->second.at >= kLiveAfter) {
            g_liveAt[run->second.quest] = now;
            // What the game really played (the sound of the line it picked): the next test
            // shows whether host and guest play the same song, line ids aside.
            if (g_playLogs.fetch_add(1, std::memory_order_relaxed) < 200) {
                auto* snd = self->topicSound ? reinterpret_cast<RE::TESForm*>(self->topicSound) : nullptr;
                LOG_I(Sync, "radio: {} scene {} phase {} topic {:08X} ended after {} ms; line asked {:08X}, sound "
                      "played {:08X} ({:.1f} s, done {})", g_host ? "host" : "guest", sceneName(run->second.scene),
                      run->second.phase, run->second.topic,
                      std::chrono::duration_cast<milliseconds>(now - run->second.at).count(), run->second.info,
                      snd ? snd->GetFormID() : 0u, self->soundDuration, self->soundDone);
            }
        } else {
            ++g_silent;
        }
        g_running.erase(run);
    }
    for (auto it = g_holds.begin(); it != g_holds.end(); ++it)
        if (it->second.action == self) {
            release(it->first, "the action ended");
            break;
        }
}

bool hookSlot(std::uintptr_t* vtbl, std::size_t slot, std::atomic<action_t>& orig, action_t mine) {
    const auto was = vtbl[slot];
    if (!rtti::inGameImage(was)) return false;
    orig = reinterpret_cast<action_t>(was);
    const auto ptr = reinterpret_cast<std::uintptr_t>(mine);
    return REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[slot]), &ptr, sizeof(ptr));
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.radioSync;
    g_restartOn = s.radioRestart;
}

void install() {
    if (g_installed.exchange(true)) return;
    const auto base = rtti::imageBase();
    const REL::Relocation<std::uintptr_t> where{RE::VTABLE::BGSSceneActionRadio[0]};
    const auto address = where.address();
    char cls[96] = "?";
    std::uint32_t offset = 0xFFFFFFFFu;
    const bool named = rtti::inGameImage(address) && rtti::className(address, cls, sizeof(cls), &offset);
    if (!named || std::strcmp(cls, ".?AVBGSSceneActionRadio@@") != 0 || offset != 0) {
        g_on = false;
        LOG_W(Sync, "radio: NOT synced: the radio action's table at +{:X} reads as class '{}' offset {}",
              address - base, named ? cls : "unreadable", offset);
        return;
    }
    auto* vtbl = reinterpret_cast<std::uintptr_t*>(address);
    const bool start = hookSlot(vtbl, kStartActionSlot, g_origStart, &startThunk);
    const bool end = start && hookSlot(vtbl, kEndActionSlot, g_origEnd, &endThunk);
    if (!start || !end) {
        g_on = false;
        LOG_W(Sync, "radio: NOT synced: could not hook the radio action (start {}, end {})", start, end);
        return;
    }
    LOG_I(Sync, "radio: radio actions hooked (table +{:X}); in a session every PC plays the host's radio lines{}",
          address - base, g_on ? "" : " (radio_sync = 0: off)");
}

void setRole(bool guest, bool host) {
    g_guest = guest;
    g_host = host;
}

std::vector<RadioLine> take() {
    std::vector<RadioLine> out;
    {
        std::scoped_lock lock(g_mtx);
        out.swap(g_out);
    }
    // Not under g_mtx: startThunk takes g_mtx while holding g_state.
    std::scoped_lock state(g_state);
    g_sent += out.size();
    return out;
}

namespace {

void applyLocked(const RadioLine& line) {
    ++g_heard;
    const auto now = clock::now();
    if (!line.info) {
        if (logMore())
            LOG_D(Sync, "radio: host's scene {} topic {:08X}: the host's game picked the line itself; ours does too",
                  sceneName(line.scene), line.topic);
        return;
    }
    if (line.liveMs == 0) {
        // Starting now on a station the host hears: our game plays the same line when its
        // action starts (a guest in step is a little behind the host, so this comes first).
        g_picks[line.topic] = Pick{line, now, false};
        return;
    }
    // The host hears this line (it is still playing liveMs after it started).
    ++g_heardLive;
    auto p = g_picks.find(line.topic);
    if (p == g_picks.end() || !(p->second.line.scene == line.scene && p->second.line.info == line.info))
        g_picks[line.topic] = Pick{line, now, false};
    if (!settle(line, false)) g_expect.push_back(Expect{line, now + kInStepWait});
}

void onFrameLocked() {
    if (g_holds.empty() && !(g_on && (g_guest || g_host))) return;
    const auto now = clock::now();
    // Held topics whose line the game took (or that waited too long): put back.
    std::vector<std::uint32_t> done;
    for (const auto& [id, h] : g_holds)
        if ((h.wanted && h.wanted->saidOnce) || now > h.until) done.push_back(id);
    for (auto id : done) {
        auto it = g_holds.find(id);
        release(id, it != g_holds.end() && it->second.wanted && it->second.wanted->saidOnce ? "picked" : "timed out");
    }
    // Radio actions still playing kLiveAfter after they started: someone hears that station.
    for (auto& [a, r] : g_running) {
        if (r.live || now - r.at < kLiveAfter) continue;
        r.live = true;
        ++g_live;
        const bool wasHeard = heardHere(r.quest, now);
        g_liveAt[r.quest] = now;
        if (g_host) {
            // The guests put their station in step with this line (radio.h).
            const auto ms = std::chrono::duration_cast<milliseconds>(now - r.at).count();
            const RadioLine line{r.scene, r.topic, r.info, r.phase, static_cast<std::uint16_t>(std::min<long long>(ms, 60000))};
            {
                std::scoped_lock lock(g_mtx);
                if (g_out.size() < 256) g_out.push_back(line);
            }
            if (logMore())
                LOG_I(Sync, "radio: {}scene {} phase {} topic {:08X} line {:08X} is heard here ({} ms in); the guests "
                      "get in step with it", wasHeard ? "" : "station tuned in: ", sceneName(r.scene), r.phase, r.topic,
                      r.info, ms);
        } else if (!wasHeard && logMore()) {
            LOG_I(Sync, "radio: station tuned in here: scene {} phase {} topic {:08X} line {:08X}{}", sceneName(r.scene),
                  r.phase, r.topic, r.info, r.info ? " (the host's)" : " (our game's own pick)");
        }
    }
    if (!g_restarting.empty()) tendRestartsLocked(now);
    // Lines the host hears that our game should have started by now.
    for (auto it = g_expect.begin(); it != g_expect.end();) {
        if (settle(it->line, now >= it->by)) it = g_expect.erase(it);
        else ++it;
    }
    for (auto it = g_picks.begin(); it != g_picks.end();) {
        if (now - it->second.at > seconds(60)) it = g_picks.erase(it);
        else ++it;
    }
    for (auto it = g_liveAt.begin(); it != g_liveAt.end();) {
        if (now - it->second > std::chrono::minutes(5)) it = g_liveAt.erase(it);
        else ++it;
    }
    // Radio actions whose end we never saw (a scene stopped some other way).
    for (auto it = g_running.begin(); it != g_running.end();) {
        if (now - it->second.at > std::chrono::minutes(15)) it = g_running.erase(it);
        else ++it;
    }
    if (now >= g_summaryAt) {
        g_summaryAt = now + seconds(60);
        std::string heard;
        for (const auto& [q, at] : g_liveAt)
            if (now - at < kLiveHold) heard += std::format("{}{:08X}", heard.empty() ? "" : ", ", q);
        LOG_I(Sync, "radio: {} lines started here ({} unheard, {} heard), {} sent, {} heard from the host ({} that it "
              "hears); {} chosen for the game ({} played, {} not seen), {} in step, {} scenes started over ({} played again, {} did not), {} on "
              "stations not heard here, {} picked by our game; heard here now: {}",
              g_started, g_silent, g_live, g_sent, g_heard, g_heardLive, g_forced, g_confirmed, g_unconfirmed, g_inStep,
              g_restarts, g_restartOk, g_restartFailed, g_notHere, g_ownPicks, heard.empty() ? "none" : heard);
    }
}

}  // namespace

void apply(const RadioLine& line) {
    if (!g_on || !g_guest || !line.scene || !line.topic) return;
    {
        std::scoped_lock state(g_state);
        applyLocked(line);
    }
    flushCalls();
}

void onFrame() {
    {
        std::scoped_lock state(g_state);
        onFrameLocked();
    }
    flushCalls();
}

void clear() {
    {
        std::scoped_lock state(g_state);
        std::vector<std::uint32_t> ids;
        for (const auto& [id, h] : g_holds) ids.push_back(id);
        for (auto id : ids) release(id, "session over");
        g_picks.clear();
        g_expect.clear();
        g_restartedAt.clear();
        g_restarting.clear();
        g_running.clear();
        g_liveAt.clear();
        g_calls.clear();
    }
    g_guest = false;
    g_host = false;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::radio
