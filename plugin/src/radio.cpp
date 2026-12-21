#include "radio.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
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
#include "puppets.h"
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
constexpr auto kLiveHold = std::chrono::minutes(6);  // a heard station stays "heard" through a song this long
constexpr auto kStepSlack = milliseconds(1500);  // ours may start this much before or after the host's: in step
constexpr auto kHoldMax = seconds(10);           // lines held back at most this long
constexpr auto kRestartGap = seconds(8);         // one station is started over at most this often
constexpr auto kStopWait = seconds(3);           // stopped scenes should be over within this
constexpr auto kStrayGuard = seconds(2);         // after a station is put in step, its other scenes are kept quiet this long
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
    std::uint32_t     scene = 0, topic = 0, quest = 0;  // topic 0: the action plays a sound, not a line
    std::uint32_t     info = 0;   // the line we made it play (0: the game's own pick); a sound action's sound
    std::uint16_t     phase = 0;
    clock::time_point at{};
    bool              live = false;  // still playing kLiveAfter after it started: someone hears it
};
std::unordered_map<const void*, Running> g_running;

struct Step {  // a line of a station: which action, and when it started (our clock)
    std::uint32_t     scene = 0, topic = 0, info = 0;
    std::uint16_t     phase = 0;
    clock::time_point at{};
    bool              valid = false;
    bool same(const Step& o) const { return valid && o.valid && scene == o.scene && topic == o.topic && phase == o.phase; }
};
// A station (quest). What "heard" means (Dec 21 third test, both logs): a station nobody
// listens to runs through its lines without playing them (each starts and ends at once);
// a station a player is tuned to plays in real time. A song is not a long line: the line
// that picks it lasts ~4 s and the song itself plays for minutes with no line running, so
// a station stays heard until one of its lines ends at once again.
struct Station {
    bool              heard = false;
    clock::time_point liveAt{};
    Step              own;             // the last line our game started
    Step              host, hostPrev;  // guest: the host's last line and the one before
};
std::unordered_map<std::uint32_t, Station> g_stations;               // by quest
std::unordered_map<std::uint32_t, clock::time_point> g_restartedAt;  // by station (quest)

struct Expect {  // guest: a line the host started, which our game (one line behind) should start very soon
    RadioLine         line;
    std::uint32_t     quest = 0;
    clock::time_point hostAt{}, by{};
};
std::vector<Expect> g_expect;

// Guest: a station being put in step: its scenes are stopped, then the host's scene is
// started (from its first line, which plays the host's line). Start is made only once the
// scenes are over (a Start while the scene is still ending is ignored: Dec 21 second test,
// the station stayed silent), and asked again until the scene plays.
struct Restarting {
    RadioLine                  line;
    std::uint32_t              scene = 0, quest = 0;
    std::vector<std::uint32_t> stopping;  // the station's scenes that were playing
    bool                       starting = false;  // Start was asked for
    bool                       playing = false;   // a radio action of the scene started since
    int                        tries = 0;
    clock::time_point          since{}, next{}, hardBy{};
};
std::unordered_map<std::uint32_t, Restarting> g_restarting;  // by station (quest)
struct Guard {  // a station just put in step: any other scene of it that starts up is stopped
    std::uint32_t     scene = 0;
    clock::time_point until{};
};
std::unordered_map<std::uint32_t, Guard> g_guard;                  // by station (quest)
std::unordered_map<std::uint32_t, clock::time_point> g_strayAt;    // by scene
std::uint64_t g_restartOk = 0, g_restartFailed = 0, g_strays = 0;
std::atomic<int> g_playLogs{0}, g_bindLogs{0};

std::mt19937  g_rng{std::random_device{}()};
std::uint64_t g_started = 0, g_silent = 0, g_live = 0, g_sent = 0, g_heard = 0, g_heardLive = 0, g_forced = 0,
              g_confirmed = 0, g_unconfirmed = 0, g_inStep = 0, g_restarts = 0, g_ownPicks = 0, g_notHere = 0,
              g_outOfStep = 0, g_songs = 0;
clock::time_point g_summaryAt{};
std::atomic<int> g_logs{0};

bool logMore() { return g_logs.fetch_add(1, std::memory_order_relaxed) < 600; }

// Scene calls asked for while g_state was held; made once it is let go.
struct SceneCall {
    std::uint32_t scene = 0;
    const char*   fn = "";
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

class NoopCall final : public RE::BSScript::IStackCallbackFunctor {
public:
    void operator()(RE::BSScript::Variable) override {}
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}
};

// Game thread.
bool callScene(std::uint32_t sceneId, const char* fn) {
    auto v = vm();
    auto* form = sceneId ? RE::TESForm::GetFormByID(sceneId) : nullptr;
    if (!v || !form || form->GetFormType() != RE::ENUM_FORM_ID::kSCEN) return false;
    const auto type = static_cast<std::uint32_t>(RE::BSScript::kScene);
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(type, form);
    if (h == handles.EmptyHandle()) return false;
    using Callback = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>;
    if (v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall})) return true;
    // Dec 21 third test: "Stop REFUSED" on DiamondCityRadioMusicScene2 and the DJ scene, so
    // the guest's station never moved. The VM sends a call to the script object bound to
    // the form, and the game binds one only to scenes that carry scripts (the scene that
    // could be stopped in the second test does). Bind one ourselves and ask again, as for
    // the stand-ins (puppets.cpp).
    const bool bound = ensureScriptObject(form, type);
    const bool ok = bound && v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall});
    if (g_bindLogs.fetch_add(1, std::memory_order_relaxed) < 40)
        LOG_I(Sync, "radio: scene {}: {} refused at first (no script object on the scene); one {}, asked again: {}",
              sceneName(sceneId), fn, bound ? "bound" : "could NOT be bound", ok ? "accepted" : "REFUSED");
    return ok;
}

// A station someone hears here.
bool heardHere(std::uint32_t quest, clock::time_point now) {
    if (!quest) return false;
    auto it = g_stations.find(quest);
    return it != g_stations.end() && it->second.heard && now - it->second.liveAt < kLiveHold;
}

std::uint32_t questOf(std::uint32_t topicId) {
    auto* topic = topicId ? RE::TESForm::GetFormByID<RE::TESTopic>(topicId) : nullptr;
    return topic && topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u;
}

bool sceneActive(std::uint32_t sceneId) {
    auto* scene = sceneId ? RE::TESForm::GetFormByID<RE::BGSScene>(sceneId) : nullptr;
    return scene && (scene->niFlags.flags & kSceneActive) != 0;
}

bool stopsQuest(std::uint32_t sceneId) {
    auto* scene = sceneId ? RE::TESForm::GetFormByID<RE::BGSScene>(sceneId) : nullptr;
    return scene && (scene->flags & kSceneStopsQuest) != 0;
}

// The scenes of a station that are playing now.
std::vector<std::uint32_t> activeScenes(std::uint32_t questId) {
    std::vector<std::uint32_t> out;
    auto* quest = questId ? RE::TESForm::GetFormByID<RE::TESQuest>(questId) : nullptr;
    if (!quest) return out;
    for (auto* scene : quest->scenes)
        if (scene && (scene->niFlags.flags & kSceneActive)) out.push_back(scene->GetFormID());
    return out;
}

// Guest: a scene of a station we just put in step started up by itself (a stopped scene
// may start the station's next one as it ends): stop it, one voice per station.
void stray(std::uint32_t sceneId, std::uint32_t wanted, clock::time_point now) {
    auto& at = g_strayAt[sceneId];
    if (at != clock::time_point{} && now - at < seconds(1)) return;
    at = now;
    if (stopsQuest(sceneId)) return;
    ++g_strays;
    g_calls.push_back({sceneId, "Stop"});
    if (logMore())
        LOG_I(Sync, "radio: scene {} started up while the station is put in step on scene {}; stopped", sceneName(sceneId),
              sceneName(wanted));
}

// Guest: our station is not where the host's is, and the host's just started a scene
// (its first line): stop what our station plays and start that scene, so it plays the
// host's line now.
void restart(const RadioLine& line, std::uint32_t quest, const std::string& why) {
    const auto now = clock::now();
    if (!g_restartOn) {
        if (logMore()) LOG_I(Sync, "radio: station {:08X} out of step ({}); not put in step: radio_restart = 0", quest, why);
        return;
    }
    if (g_restarting.contains(quest)) return;
    auto& last = g_restartedAt[quest];
    if (last != clock::time_point{} && now - last < kRestartGap) {
        if (logMore())
            LOG_I(Sync, "radio: station {:08X} out of step ({}); not put in step again: it was a moment ago", quest, why);
        return;
    }
    if (!RE::TESForm::GetFormByID<RE::BGSScene>(line.scene) || stopsQuest(line.scene)) {
        if (logMore())
            LOG_I(Sync, "radio: station {:08X} out of step ({}); host's scene {} cannot be started here", quest, why,
                  sceneName(line.scene));
        return;
    }
    auto playing = activeScenes(quest);
    for (auto s : playing)
        if (stopsQuest(s)) {
            if (logMore())
                LOG_I(Sync, "radio: station {:08X} out of step ({}); left alone: its scene {} ends the station when "
                      "stopped", quest, why, sceneName(s));
            return;
        }
    last = now;
    ++g_restarts;
    // When the scene starts, its first action plays the host's line.
    if (line.info) g_picks[line.topic] = Pick{line, now, false};
    for (auto s : playing) g_calls.push_back({s, "Stop"});
    Restarting r;
    r.line = line;
    r.scene = line.scene;
    r.quest = quest;
    r.stopping = playing;
    r.since = now;
    r.hardBy = now + kStopWait;
    LOG_I(Sync, "radio: station {:08X} put in step with the host: {}; {} scene(s) of it stopped, then scene {} starts on "
          "the host's line {:08X}", quest, why, playing.size(), sceneName(line.scene), line.info);
    g_restarting[quest] = std::move(r);
}

// Guest, every frame: stations being put in step.
void tendRestartsLocked(clock::time_point now) {
    for (auto it = g_restarting.begin(); it != g_restarting.end();) {
        auto& r = it->second;
        const auto name = sceneName(r.scene);
        const auto ms = std::chrono::duration_cast<milliseconds>(now - r.since).count();
        if (r.playing) {
            ++g_restartOk;
            LOG_I(Sync, "radio: station {:08X} in step: scene {} plays ({} Start call(s), {} ms after the host's line came)",
                  r.quest, name, r.tries, ms);
            g_guard[r.quest] = Guard{r.scene, now + kStrayGuard};
            it = g_restarting.erase(it);
            continue;
        }
        if (!r.starting) {
            // Start only once the scenes are over: a Start while the scene is still ending is ignored.
            bool busy = sceneActive(r.scene);
            for (auto s : r.stopping) busy = busy || sceneActive(s);
            if (busy && now < r.hardBy) {
                ++it;
                continue;
            }
            if (busy)
                LOG_W(Sync, "radio: station {:08X}: its scenes are still active {} ms after Stop; starting scene {} anyway",
                      r.quest, ms, name);
            r.starting = true;
            if (r.line.info) g_picks[r.line.topic] = Pick{r.line, now, false};
        } else if (now < r.next) {
            ++it;
            continue;
        } else if (sceneActive(r.scene) && now - r.since < seconds(20)) {
            // Active but no radio action yet (it may begin with a pause): give it time.
            r.next = now + kStartCheck;
            ++it;
            continue;
        }
        if (r.tries >= kStartTries) {
            ++g_restartFailed;
            LOG_E(Sync, "radio: scene {} did NOT play after {} Start calls; station {:08X} may be silent here (active {})",
                  name, r.tries, r.quest, sceneActive(r.scene));
            it = g_restarting.erase(it);
            continue;
        }
        ++r.tries;
        r.next = now + kStartCheck;
        // ForceStart after the first try.
        g_calls.push_back({r.scene, r.tries == 1 ? "Start" : "ForceStart"});
        if (r.tries > 1)
            LOG_W(Sync, "radio: scene {} not playing {} ms after the host's line; asking again (try {})", name, ms, r.tries);
        ++it;
    }
}

// Makes the scene calls asked for while g_state was held. Called with g_state NOT held,
// on the game thread.
void flushCalls() {
    std::vector<SceneCall> calls;
    {
        std::scoped_lock lock(g_state);
        calls.swap(g_calls);
    }
    for (auto& c : calls)
        if (!callScene(c.scene, c.fn)) LOG_W(Sync, "radio: scene {}: {} REFUSED by the game", sceneName(c.scene), c.fn);
}

// Guest: our station is not in step with this line of the host's.
void outOfStep(const RadioLine& line, std::uint32_t quest, const Station& st) {
    ++g_outOfStep;
    const auto now = clock::now();
    const std::string ours = st.own.valid
        ? std::format("ours last started scene {} phase {} {:.1f} s ago", sceneName(st.own.scene), st.own.phase,
                      std::chrono::duration<double>(now - st.own.at).count())
        : std::string("ours has started no line yet");
    if (line.phase != 0) {
        // A scene can only be started from its first line.
        if (logMore())
            LOG_I(Sync, "radio: host's scene {} phase {} line {:08X}: {}; put in step when the host's station starts its "
                  "next scene", sceneName(line.scene), line.phase, line.info, ours);
        return;
    }
    restart(line, quest, std::format("the host started scene {}, {}", sceneName(line.scene), ours));
}

// Guest: a line the host's station started at `hostAt` (our clock), on a station we hear.
void judge(const RadioLine& line, std::uint32_t quest, clock::time_point hostAt) {
    const auto now = clock::now();
    auto& st = g_stations[quest];
    if (g_restarting.contains(quest)) return;  // being put in step right now
    Step h{line.scene, line.topic, line.info, line.phase, hostAt, true};
    if (st.own.same(h) && st.own.at + kStepSlack >= hostAt) {
        ++g_inStep;
        if (logMore())
            LOG_I(Sync, "radio: in step: scene {} phase {}: ours started {} ms {} the host's (line: host's {:08X}, ours "
                  "asked {:08X})", sceneName(line.scene), line.phase,
                  std::abs(std::chrono::duration_cast<milliseconds>(st.own.at - hostAt).count()),
                  st.own.at >= hostAt ? "after" : "before", line.info, st.own.info);
        return;
    }
    // One line behind the host (still on the line it played before this one): ours should
    // start this one within a moment.
    if (st.own.same(st.hostPrev)) {
        g_expect.push_back(Expect{line, quest, hostAt, now + kStepSlack});
        return;
    }
    outOfStep(line, quest, st);
}

std::uint32_t formIdOf(const void* form) {
    return form ? static_cast<const RE::TESForm*>(form)->GetFormID() : 0u;
}

// What the action is playing, read from it while it runs (for the log: the proof of which
// song each PC really plays).
std::string playingNow(const RE::BGSSceneActionRadio* a) {
    return std::format("sound {:08X}, topic sound {:08X}, {:.1f} s long, done {}, fail timer {:.1f}",
                       formIdOf(reinterpret_cast<const RE::TESForm*>(a->sound)),
                       formIdOf(reinterpret_cast<const RE::TESForm*>(a->topicSound)), a->soundDuration, a->soundDone,
                       a->failTimer);
}

void startThunk(RE::BGSSceneActionRadio* self, RE::BGSScene* scene) {
    const auto orig = g_origStart.load();
    if (!self || !g_on || !(g_guest || g_host)) {
        if (orig) orig(self, scene);
        return;
    }
    const auto now = clock::now();
    const auto sceneId = idOf(scene);
    auto* topic = self->topic;
    if (!topic) {
        // A radio action that plays a sound, not a line (the songs may be these): only
        // watched, so the log shows what each PC plays and for how long.
        const std::uint32_t quest = scene && scene->parentQuest ? scene->parentQuest->GetFormID() : 0u;
        {
            std::scoped_lock state(g_state);
            ++g_songs;
            g_running[self] = Running{sceneId, 0u, quest, formIdOf(reinterpret_cast<const RE::TESForm*>(self->sound)),
                                      self->startPhase, now};
        }
        if (orig) orig(self, scene);
        return;
    }
    const auto topicId = topic->GetFormID();
    const std::uint32_t quest = topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u;
    RE::TESTopicInfo* forced = nullptr;
    {
        std::scoped_lock state(g_state);
        ++g_started;
        const bool heard = heardHere(quest, now);
        if (g_host) {
            // Every line is chosen here (we cannot tell yet whether anyone hears it), but
            // only a heard station's lines go to the guests as they start (so a guest's game,
            // a moment behind, asks for the same line), and every line that really plays
            // goes again once it has played kLiveAfter (onFrame): that one the guests put
            // their station in step with (a line of a station just tuned out starts and
            // ends at once, and must not move anybody's radio).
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
                if ((heard || g_restarting.contains(quest)) && logMore())
                    LOG_I(Sync, "radio: our scene {} phase {} topic {:08X}: the host's line {:08X} {}",
                          sceneName(sceneId), self->startPhase, topicId, it->second.line.info,
                          forced ? "is asked for" : "could NOT be asked for (not found here)");
            } else {
                ++g_ownPicks;
                if (heard && logMore())
                    LOG_D(Sync, "radio: our scene {} phase {} topic {:08X}: no line from the host for it; the game "
                          "picks", sceneName(sceneId), self->startPhase, topicId);
            }
            // A station being put in step, or just put in step: only the host's scene plays.
            if (auto r = g_restarting.find(quest); r != g_restarting.end()) {
                if (sceneId == r->second.scene) {
                    if (r->second.starting) r->second.playing = true;
                } else {
                    stray(sceneId, r->second.scene, now);
                }
            } else if (auto g = g_guard.find(quest); g != g_guard.end()) {
                if (now >= g->second.until) g_guard.erase(g);
                else if (sceneId != g->second.scene) stray(sceneId, g->second.scene, now);
            }
        }
        auto& st = g_stations[quest];
        st.own = Step{sceneId, topicId, forced ? forced->GetFormID() : 0u, self->startPhase, now, true};
        if (g_guest) {
            // A line of the host's we were waiting for (we are a moment behind it).
            for (auto e = g_expect.begin(); e != g_expect.end(); ++e) {
                if (!(e->line.scene == sceneId && e->line.topic == topicId && e->line.phase == self->startPhase)) continue;
                ++g_inStep;
                if (logMore())
                    LOG_I(Sync, "radio: in step: scene {} phase {}: ours started {} ms after the host's (line: host's "
                          "{:08X}, ours asked {:08X})", sceneName(sceneId), self->startPhase,
                          std::chrono::duration_cast<milliseconds>(now - e->hostAt).count(), e->line.info, st.own.info);
                g_expect.erase(e);
                break;
            }
        }
        g_running[self] = Running{sceneId, topicId, quest, forced ? forced->GetFormID() : 0u, self->startPhase, now};
    }
    if (orig) orig(self, scene);
    // The game may have picked the line already.
    std::scoped_lock state(g_state);
    if (forced && forced->saidOnce) release(topicId, "picked as the action started");
}

void endThunk(RE::BGSSceneActionRadio* self, RE::BGSScene* scene) {
    // Read before the game ends the action (it clears these): what was really played.
    std::string played;
    if (self && g_on && (g_guest || g_host)) played = playingNow(self);
    if (const auto orig = g_origEnd.load()) orig(self, scene);
    if (!self) return;
    std::scoped_lock state(g_state);
    auto run = g_running.find(self);
    if (run != g_running.end()) {
        const auto now = clock::now();
        const auto& r = run->second;
        auto& st = g_stations[r.quest];
        if (r.live || now - r.at >= kLiveAfter) {
            st.heard = true;
            st.liveAt = now;
            if (g_playLogs.fetch_add(1, std::memory_order_relaxed) < 400)
                LOG_I(Sync, "radio: {} scene {} phase {} {} ended after {} ms; {} {:08X}; {}", g_host ? "host" : "guest",
                      sceneName(r.scene), r.phase, r.topic ? std::format("topic {:08X}", r.topic) : std::string("(a sound)"),
                      std::chrono::duration_cast<milliseconds>(now - r.at).count(), r.topic ? "line asked" : "its sound",
                      r.info, played);
        } else {
            ++g_silent;
            // A line that starts and ends at once: nobody is tuned to this station (any more).
            if (r.topic && st.heard) {
                st.heard = false;
                if (logMore())
                    LOG_I(Sync, "radio: station {:08X} is not heard here any more (scene {} phase {} ended at once)", r.quest,
                          sceneName(r.scene), r.phase);
            }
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
    const auto hostAt = now - milliseconds(line.liveMs);
    if (line.liveMs) ++g_heardLive;
    // Our game plays the same line when its action starts (a guest in step is a moment
    // behind the host, so this comes first).
    if (line.info) {
        auto p = g_picks.find(line.topic);
        if (p == g_picks.end() || !(p->second.line.scene == line.scene && p->second.line.info == line.info) ||
            now - p->second.at >= kPickFresh)
            g_picks[line.topic] = Pick{line, now, false};
    }
    // "Starts now": only the line to ask for. The host tells it again once it really plays.
    if (!line.liveMs) return;
    const auto quest = questOf(line.topic);
    if (!quest) return;
    auto& st = g_stations[quest];
    st.hostPrev = st.host;
    st.host = Step{line.scene, line.topic, line.info, line.phase, hostAt, true};
    // A station nobody hears here runs through its lines without playing them: nothing
    // to put in step.
    if (!heardHere(quest, now)) {
        ++g_notHere;
        return;
    }
    judge(line, quest, hostAt);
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
        auto& st = g_stations[r.quest];
        const bool wasHeard = heardHere(r.quest, now);
        st.heard = true;
        st.liveAt = now;
        const auto ms = std::chrono::duration_cast<milliseconds>(now - r.at).count();
        // The action lives in its scene's form for the whole game: safe to read here.
        const auto what = playingNow(static_cast<const RE::BGSSceneActionRadio*>(a));
        if (!r.topic) {
            if (logMore())
                LOG_I(Sync, "radio: {} scene {} phase {} plays a sound ({} ms in): {}", g_host ? "host" : "guest",
                      sceneName(r.scene), r.phase, ms, what);
            continue;
        }
        if (g_host) {
            // It really plays: the guests put their station in step with it.
            const RadioLine line{r.scene, r.topic, r.info, r.phase, static_cast<std::uint16_t>(std::min<long long>(ms, 60000))};
            {
                std::scoped_lock lock(g_mtx);
                if (g_out.size() < 256) g_out.push_back(line);
            }
        }
        if (logMore())
            LOG_I(Sync, "radio: {}{} scene {} phase {} topic {:08X} line asked {:08X} plays ({} ms in): {}",
                  wasHeard ? "" : "station tuned in: ", g_host ? "host" : "guest", sceneName(r.scene), r.phase, r.topic,
                  r.info, ms, what);
    }
    if (!g_restarting.empty()) tendRestartsLocked(now);
    // Lines of the host's that our game, one line behind, should have started by now.
    for (auto it = g_expect.begin(); it != g_expect.end();) {
        if (now < it->by) {
            ++it;
            continue;
        }
        const auto e = *it;
        it = g_expect.erase(it);
        if (heardHere(e.quest, now) && !g_restarting.contains(e.quest)) outOfStep(e.line, e.quest, g_stations[e.quest]);
    }
    for (auto it = g_picks.begin(); it != g_picks.end();) {
        if (now - it->second.at > seconds(60)) it = g_picks.erase(it);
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
        for (const auto& [q, st] : g_stations)
            if (st.heard && now - st.liveAt < kLiveHold) heard += std::format("{}{:08X}", heard.empty() ? "" : ", ", q);
        LOG_I(Sync, "radio: {} lines started here ({} ended at once, {} heard), {} sound actions, {} sent, {} from the host "
              "({} on stations not heard here); {} chosen for the game ({} seen taken, {} not seen), {} in step, {} out of "
              "step, {} stations put in step ({} played, {} did not, {} stray scenes stopped), {} picked by our game; heard "
              "here now: {}",
              g_started, g_silent, g_live, g_songs, g_sent, g_heard, g_notHere, g_forced, g_confirmed, g_unconfirmed,
              g_inStep, g_outOfStep, g_restarts, g_restartOk, g_restartFailed, g_strays, g_ownPicks,
              heard.empty() ? "none" : heard);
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
        g_guard.clear();
        g_strayAt.clear();
        g_running.clear();
        g_stations.clear();
        g_calls.clear();
    }
    g_guest = false;
    g_host = false;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::radio
