#include "scenes.h"
#include "diag.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "load_watch.h"
#include "puppets.h"

namespace wp::plugin::scenes {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr std::uint32_t kSceneActive = 0x1;             // BGSScene::BOOL_BITS::kActive
constexpr std::uint32_t kPlayerDialogue = 1u << 5;      // BGSScene::FLAG::kPlayerDialogue
constexpr std::uint32_t kPlayerRadio = 1u << 7;         // BGSScene::FLAG::kPlayerRadioStation
constexpr auto kLook = milliseconds(250);
constexpr auto kTellAgain = seconds(5);     // host: a scene that still plays is told again this often
constexpr auto kOwnChance = milliseconds(1500);  // guest: our own game gets this long to start it by itself
constexpr auto kPlayedLately = seconds(10); // guest: ours played this short a while ago: not started again
constexpr auto kStartCheck = seconds(2);
constexpr int  kStartTries = 2;
constexpr std::uint32_t kLatePhase = 1;     // guest: a scene first heard of beyond this phase is not started here
constexpr float kStarted = 1.f, kStillPlays = 2.f, kEnded = 0.f;

std::atomic<bool> g_on{true}, g_active{false}, g_weHost{false}, g_installed{false};
std::atomic<int>  g_stopAfter{20};
std::mutex               g_mtx;   // g_out, g_skip
std::vector<StoryEvent>  g_out;
std::vector<std::string> g_skip;  // quest editor IDs, lower case; a trailing * = starts with

// Game thread only.
struct Track {
    RE::BGSScene*     scene = nullptr;
    std::uint32_t     id = 0;
    bool              active = false;
    std::uint32_t     phase = 0;
    clock::time_point lastActive{}, toldAt{};
};
std::vector<Track>                             g_tracks;
std::unordered_map<std::uint32_t, std::size_t> g_trackOf;
bool                                           g_first = true;
struct Heard {  // guest: what the host said about one scene
    bool              playing = false, settled = false, stopped = false;
    std::uint32_t     phase = 0;
    clock::time_point since{}, endedAt{}, dueAt{};
    int               tries = 0;
};
std::unordered_map<std::uint32_t, Heard> g_heard;
clock::time_point g_lookAt{}, g_summaryAt{};
std::uint64_t     g_told = 0, g_got = 0, g_startedHere = 0, g_ownStarts = 0, g_stoppedHere = 0, g_gaveUp = 0, g_unknown = 0;
int               g_logs = 0;

bool logNow() {
    if (g_logs >= 400) return false;
    ++g_logs;
    return true;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string sceneName(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    const char* ed = form ? form->GetFormEditorID() : nullptr;
    return ed && *ed ? std::format("{:08X} {}", id, ed) : std::format("{:08X}", id);
}

// A random encounter's quest ("RE" and a capital letter): encounters.h runs those.
bool encounterQuest(const std::string& ed) {
    return ed.size() > 2 && ed[0] == 'R' && ed[1] == 'E' && ed[2] >= 'A' && ed[2] <= 'Z';
}

bool skippedQuest(RE::TESQuest* q) {
    if (!q) return false;
    const std::string raw = q->formEditorID.c_str();
    if (encounterQuest(raw)) return true;
    const auto ed = lower(raw);
    std::scoped_lock lock(g_mtx);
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

// Scenes that are ours to keep in step: no radio station, no talk with a player in it.
bool shared(RE::BGSScene* scene) {
    if (!scene || (scene->flags & (kPlayerDialogue | kPlayerRadio)) != 0) return false;
    if (skippedQuest(scene->parentQuest)) return false;
    for (auto* action : scene->actions) {
        if (!action) continue;
        const auto type = action->GetActionType();
        if (type == RE::SCENE_ACTION_TYPE::kPlayerDialogue || type == RE::SCENE_ACTION_TYPE::kRadio) return false;
    }
    return true;
}

void push(std::uint32_t scene, std::uint32_t phase, float value) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 256) g_out.push_back({kNoPlayer, StoryKind::Scene, scene, phase, value});
}

class NoopCall final : public RE::BSScript::IStackCallbackFunctor {
public:
    void operator()(RE::BSScript::Variable) override {}
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}
};

// Papyrus Scene.Start / Scene.Stop on one of our scenes. The VM sends a call to the script
// object bound to the form, and the game binds one only to scenes that carry scripts, so
// one is bound when the first try is refused (as radio.cpp found on Dec 21).
bool callScene(RE::BGSScene* scene, const char* fn) {
    auto* game = RE::GameVM::GetSingleton();
    auto  v = game ? game->GetVM() : nullptr;
    if (!v || !scene) return false;
    const auto type = static_cast<std::uint32_t>(RE::BSScript::kScene);
    const auto& handles = v->GetObjectHandlePolicy();
    const auto  h = handles.GetHandleForObject(type, static_cast<const RE::TESForm*>(scene));
    if (h == handles.EmptyHandle()) return false;
    using Callback = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>;
    if (v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall})) return true;
    return ensureScriptObject(scene, type) && v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall});
}

// Every scene of our own game: which play, and in which phase. The host tells the guests
// what changed; a guest only keeps up with its own.
void look(clock::time_point now) {
    const bool host = g_weHost;
    int        told = 0;
    for (auto& t : g_tracks) {
        const bool          active = (t.scene->niFlags.flags & kSceneActive) != 0;
        const std::uint32_t phase = active ? t.scene->currentActivePhase : 0u;
        const bool          wasActive = t.active;
        const auto          oldPhase = t.phase;
        t.active = active;
        t.phase = phase;
        if (active) t.lastActive = now;
        if (active && !wasActive && !g_first) ++g_ownStarts;
        if (!host || told >= 40) continue;
        float what = -1.f;
        if (active && !wasActive) what = g_first ? kStillPlays : kStarted;
        else if (!active && wasActive) what = kEnded;
        else if (active && (phase != oldPhase || now - t.toldAt >= kTellAgain)) what = kStillPlays;
        if (what < 0.f) continue;
        t.toldAt = now;
        ++told;
        ++g_told;
        push(t.id, phase, what);
        if (what != kStillPlays && logNow())
            LOG_I(Sync, "scenes: our scene {} {}; the guests are told", sceneName(t.id),
                  what == kStarted ? std::format("started (phase {})", phase) : std::string("ended"));
    }
    g_first = false;
}

// Guest: scenes the host plays that ours should, and scenes the host ended that ours still plays.
void follow(clock::time_point now) {
    const int stopAfter = g_stopAfter;
    for (auto it = g_heard.begin(); it != g_heard.end();) {
        auto&      h = it->second;
        const auto at = g_trackOf.find(it->first);
        if (at == g_trackOf.end()) {
            it = g_heard.erase(it);
            continue;
        }
        auto& t = g_tracks[at->second];
        if (h.playing) {
            if (!h.settled) {
                if (t.active || t.lastActive >= h.since ||
                    (t.lastActive != clock::time_point{} && h.since - t.lastActive < kPlayedLately)) {
                    // Ours plays it too, or just did.
                    if (h.tries && logNow())
                        LOG_I(Sync, "scenes: {} plays in our game too now ({} Start call(s))", sceneName(it->first), h.tries);
                    if (h.tries) ++g_startedHere;
                    h.settled = true;
                } else if (now >= h.dueAt) {
                    if (h.tries >= kStartTries) {
                        h.settled = true;
                        ++g_gaveUp;
                        if (logNow())
                            LOG_W(Sync, "scenes: the host plays {}, but it did NOT start in our game after {} tries (its quest "
                                        "may not be running here); left alone",
                                  sceneName(it->first), h.tries);
                    } else {
                        ++h.tries;
                        h.dueAt = now + kStartCheck;
                        const bool sent = callScene(t.scene, "Start");
                        if (logNow())
                            LOG_I(Sync, "scenes: the host plays {} (phase {}) and our game did not start it by itself; "
                                        "Scene.Start {} (try {})",
                                  sceneName(it->first), h.phase, sent ? "sent" : "REFUSED", h.tries);
                    }
                }
            }
            ++it;
            continue;
        }
        // Ended on the host.
        if (t.active && stopAfter > 0 && !h.stopped && now - h.endedAt >= seconds(stopAfter)) {
            h.stopped = true;
            ++g_stoppedHere;
            const bool sent = callScene(t.scene, "Stop");
            if (logNow())
                LOG_I(Sync, "scenes: the host's {} ended {} s ago and ours still plays (phase {}); Scene.Stop {}",
                      sceneName(it->first), stopAfter, t.phase, sent ? "sent" : "REFUSED");
        }
        if (!t.active && now - h.endedAt > seconds(60)) it = g_heard.erase(it);
        else ++it;
    }
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncScenes;
    g_stopAfter = s.sceneStopAfter;
    std::scoped_lock lock(g_mtx);
    g_skip.clear();
    for (const auto& v : s.sceneSkip) g_skip.push_back(lower(v));
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "scenes: sync_scenes 0; every game runs its scripted scenes by itself");
        return;
    }
    std::size_t all = 0;
    if (auto* data = RE::TESDataHandler::GetSingleton()) {
        for (auto* scene : data->GetFormArray<RE::BGSScene>()) {
            if (!scene) continue;
            ++all;
            if (!shared(scene)) continue;
            g_trackOf.emplace(scene->GetFormID(), g_tracks.size());
            g_tracks.push_back({scene, scene->GetFormID()});
        }
    }
    LOG_I(Sync, "scenes: {} of the game's {} scenes are kept in step with the host's (sync_scenes = 1; radio stations, talks "
                "with a player, random encounters and scene_skip left out); a scene the host ended is ended here after {} s",
          g_tracks.size(), all, g_stopAfter.load());
}

void setHost(bool host) { g_weHost = host; }

std::vector<StoryEvent> take() {
    g_active = true;
    std::vector<StoryEvent> out;
    std::scoped_lock        lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const StoryEvent& e) {
    if (!g_on || g_weHost || e.kind != StoryKind::Scene) return;
    ++g_got;
    if (!g_trackOf.count(e.a)) {
        ++g_unknown;
        return;
    }
    const auto now = clock::now();
    const bool playing = e.value != kEnded;
    auto [it, added] = g_heard.try_emplace(e.a);
    auto& h = it->second;
    h.phase = e.b;
    if (playing) {
        if (added || !h.playing) {
            h = {};
            h.playing = true;
            h.phase = e.b;
            h.since = now;
            h.dueAt = now + kOwnChance;
            // First heard of when it is already far along: it can only be started from
            // its beginning, which would play what is long over. Left to our own game.
            if (e.value == kStillPlays && e.b > kLatePhase) h.settled = true;
        }
        return;
    }
    if (added || h.playing) {
        h.playing = false;
        h.endedAt = now;
    }
}

void onFrame() {
    if (!g_on || !g_active || g_tracks.empty()) return;
    const auto now = clock::now();
    if (now - g_lookAt < kLook) return;
    g_lookAt = now;
    // Behind a loading screen the scenes are being put back as the save has them.
    if (load_watch::loading()) return;
    look(now);
    if (!g_weHost) follow(now);
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        if (g_told || g_got)
            LOG_I(Sync, "scenes: so far {} told to the guests; {} heard from the host ({} not ours to follow), {} started here on "
                        "the host's word, {} not started after {} tries, {} ended here on the host's word; our own game "
                        "started {} by itself",
                  g_told, g_got, g_unknown, g_startedHere, g_gaveUp, kStartTries, g_stoppedHere, g_ownStarts);
    }
}

void clear() {
    g_active = false;
    g_heard.clear();
    g_first = true;
    for (auto& t : g_tracks) {
        t.active = false;
        t.phase = 0;
        t.toldAt = {};
    }
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::scenes
