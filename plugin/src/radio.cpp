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

constexpr auto kPickFresh = seconds(8);         // a host line older than this is not used any more
constexpr auto kInStepWait = milliseconds(1200); // our action should start within this of the host's
constexpr auto kJustStarted = milliseconds(1500);  // ours started this soon before the host's line came: out of step
constexpr auto kHoldMax = seconds(10);          // lines held back at most this long
constexpr auto kRestartGap = seconds(10);       // one scene is started over at most this often

using action_t = void (*)(RE::BGSSceneActionRadio*, RE::BGSScene*);

std::atomic<bool> g_on{true}, g_guest{false}, g_host{false}, g_installed{false};
std::atomic<action_t> g_origStart{nullptr}, g_origEnd{nullptr};

std::mutex             g_mtx;  // g_out
std::vector<RadioLine> g_out;

// Everything below is guarded by g_state. The game starts and ends radio actions on its
// worker threads (several at once: the Dec 21 guest log has them on 6 threads), while
// apply/onFrame run on the game thread. Unguarded, the maps below were changed from
// two threads at once, which corrupted the heap: the guest crashed in Sanctuary running
// a freed callback whose memory one of g_holds' freed nodes still pointed into.
// Never held while calling into the game's scene code or the Papyrus VM (lock order).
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
    clock::time_point at{};
};
std::unordered_map<const void*, Running> g_running;
std::map<std::pair<std::uint32_t, std::uint32_t>, clock::time_point> g_lastStart;  // (scene, topic)
std::unordered_map<std::uint32_t, clock::time_point> g_restartedAt;                // by scene

struct Expect {  // guest: a host line our game should start too, very soon
    RadioLine         line;
    clock::time_point by{};
};
std::vector<Expect> g_expect;

std::mt19937  g_rng{std::random_device{}()};
std::uint64_t g_started = 0, g_sent = 0, g_heard = 0, g_forced = 0, g_confirmed = 0, g_unconfirmed = 0,
              g_inStep = 0, g_restarts = 0, g_ownPicks = 0;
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
    if (logMore())
        LOG_I(Sync, "radio: topic {:08X}: line {:08X} {} ({}); {} lines put back", topicId,
              h.wanted ? h.wanted->GetFormID() : 0u,
              picked ? "PLAYED (the game took the line we chose)" : "NOT seen played", why, h.saved.size());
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

// Guest: our game is not playing the host's line in step: start the scene over, so its
// first radio action plays the host's line now.
void restart(const RadioLine& line, const char* why) {
    const auto now = clock::now();
    auto& last = g_restartedAt[line.scene];
    if (last != clock::time_point{} && now - last < kRestartGap) {
        if (logMore())
            LOG_D(Sync, "radio: scene {} not started over ({}): it was a moment ago", sceneName(line.scene), why);
        return;
    }
    last = now;
    ++g_restarts;
    // Any other radio scene of the same station playing here stops: one voice per station.
    auto* topic = RE::TESForm::GetFormByID<RE::TESTopic>(line.topic);
    const std::uint32_t quest = topic && topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u;
    std::vector<std::uint32_t> others;
    for (const auto& [a, r] : g_running)
        if (quest && r.quest == quest && r.scene != line.scene &&
            std::find(others.begin(), others.end(), r.scene) == others.end())
            others.push_back(r.scene);
    for (auto s : others) g_calls.push_back({s, "Stop", {}});
    const auto sceneId = line.scene;
    g_calls.push_back({sceneId, "Stop", [sceneId] {
                           if (!callScene(sceneId, "Start"))
                               LOG_W(Sync, "radio: scene {} stopped, but the game refused to start it again",
                                     sceneName(sceneId));
                       }});
    LOG_I(Sync, "radio: scene {} started over to play the host's line in step ({}){}", sceneName(line.scene), why,
          others.empty() ? "" : std::format("; {} other scene(s) of the station stopped", others.size()));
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
        if (!callScene(scene, fn, std::move(c.then)))
            LOG_W(Sync, "radio: scene {}: {} REFUSED by the game", sceneName(scene), fn);
    }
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
    RE::TESTopicInfo* forced = nullptr;
    std::unique_lock state(g_state);
    ++g_started;
    if (g_host) {
        auto* pick = choose(topic);
        if (pick && hold(topic, pick, self, true)) forced = pick;
        const RadioLine line{sceneId, topicId, forced ? forced->GetFormID() : 0u, self->startPhase};
        {
            std::scoped_lock lock(g_mtx);
            if (g_out.size() < 256) g_out.push_back(line);
        }
        if (logMore())
            LOG_I(Sync, "radio: our scene {} phase {} topic {:08X} {}: line {:08X}{}; the guests play it too",
                  sceneName(sceneId), self->startPhase, topicId, edidOf(topic), line.info,
                  forced ? "" : " (left to the game: nothing to choose)");
    } else {
        auto it = g_picks.find(topicId);
        if (it != g_picks.end() && !it->second.used && it->second.line.info && now - it->second.at < kPickFresh) {
            auto* info = RE::TESForm::GetFormByID<RE::TESTopicInfo>(it->second.line.info);
            if (info && hold(topic, info, self, false)) forced = info;
            it->second.used = true;
            if (logMore())
                LOG_I(Sync, "radio: our scene {} phase {} topic {:08X}: the host's line {:08X} {}", sceneName(sceneId),
                      self->startPhase, topicId, it->second.line.info,
                      forced ? "is played" : "could NOT be played (not found here)");
        } else {
            ++g_ownPicks;
            if (logMore())
                LOG_D(Sync, "radio: our scene {} phase {} topic {:08X}: no line from the host for it; the game picks",
                      sceneName(sceneId), self->startPhase, topicId);
        }
    }
    g_running[self] = Running{sceneId, topicId, topic->ownerQuest ? topic->ownerQuest->GetFormID() : 0u, now};
    g_lastStart[{sceneId, topicId}] = now;
    state.unlock();
    if (orig) orig(self, scene);
    // The game may have picked the line already.
    if (forced) {
        state.lock();
        if (forced->saidOnce) release(topicId, "picked as the action started");
    }
}

void endThunk(RE::BGSSceneActionRadio* self, RE::BGSScene* scene) {
    if (const auto orig = g_origEnd.load()) orig(self, scene);
    if (!self) return;
    std::scoped_lock state(g_state);
    g_running.erase(self);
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

void configure(const Settings& s) { g_on = s.radioSync; }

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
    g_picks[line.topic] = Pick{line, now, false};
    // Ours started this very line a moment before the host's came: it picked its own.
    auto it = g_lastStart.find({line.scene, line.topic});
    if (it != g_lastStart.end() && now - it->second < kJustStarted) {
        if (line.phase == 0) restart(line, "ours started it a moment before, with its own pick");
        else if (logMore())
            LOG_I(Sync, "radio: scene {} phase {}: ours started it a moment before with its own pick; in step from "
                  "the station's next song", sceneName(line.scene), line.phase);
        return;
    }
    g_expect.push_back(Expect{line, now + kInStepWait});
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
    // Host lines our game should have started by now.
    for (auto it = g_expect.begin(); it != g_expect.end();) {
        auto p = g_picks.find(it->line.topic);
        const bool used = p != g_picks.end() && p->second.used && p->second.line == it->line;
        if (used) {
            ++g_inStep;
            it = g_expect.erase(it);
            continue;
        }
        if (now < it->by) {
            ++it;
            continue;
        }
        if (it->line.phase == 0) restart(it->line, "ours was not playing it");
        else if (logMore())
            LOG_I(Sync, "radio: host's scene {} phase {} topic {:08X} not playing here; in step from the station's "
                  "next song", sceneName(it->line.scene), it->line.phase, it->line.topic);
        it = g_expect.erase(it);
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
        LOG_I(Sync, "radio: {} lines started here, {} sent, {} heard; {} chosen for the game ({} played, {} not seen), "
              "{} in step, {} scenes started over, {} picked by our game",
              g_started, g_sent, g_heard, g_forced, g_confirmed, g_unconfirmed, g_inStep, g_restarts, g_ownPicks);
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
        g_lastStart.clear();
        g_restartedAt.clear();
        g_running.clear();
        g_calls.clear();
    }
    g_guest = false;
    g_host = false;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::radio
