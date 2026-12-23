#include "talks.h"
#include "diag.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "crash_log.h"
#include "furniture.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "npcs.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::talks {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr std::uint32_t kPlayerRef = 0x14;
constexpr auto kLook = milliseconds(100);     // how often our own talk is looked at
constexpr auto kTellAgain = seconds(2);       // a talk that goes on is told again this often
constexpr auto kRunsOut = seconds(7);         // another player's talk we heard nothing of for this long is over
constexpr auto kValueLook = milliseconds(250);
constexpr auto kValueTail = seconds(5);       // a talk's last line may still set something this long after the menu closed
constexpr auto kHoldLongest = seconds(240);   // the host never keeps an NPC standing longer than this for one talk
constexpr std::uint32_t kConstantGlobal = 1u << 6;  // the record flag "constant" of a global variable

std::atomic<bool> g_on{true}, g_lock{true}, g_hold{true}, g_notice{true}, g_values{true};
std::atomic<bool> g_active{false}, g_weHost{false}, g_installed{false}, g_canTopic{false};
std::mutex               g_mtx;      // g_out, g_skip, g_staleHeld
std::vector<StoryEvent>  g_out;
std::vector<std::string> g_skip;     // lower case; a trailing * = starts with
std::vector<std::uint32_t> g_staleHeld;  // NPCs an earlier session's save may have kept held
std::atomic<bool>        g_staleDue{false};

// Game thread only.
struct Own {
    bool              on = false;
    std::uint32_t     npc = 0;       // our reference, 0 = not known
    clock::time_point toldAt{}, endedAt{};
};
Own g_own;
struct Other {
    std::uint32_t     npc = 0;       // our own reference of the NPC, 0 = none here
    std::string       who;
    clock::time_point until{};
    bool              held = false;  // we (the host) keep it standing
    clock::time_point heldSince{};
};
std::unordered_map<std::uint8_t, Other> g_others;
std::vector<RE::TESGlobal*>              g_globals;
std::unordered_map<std::uint32_t, float> g_valueSeen;
clock::time_point g_lookAt{}, g_valueAt{}, g_summaryAt{}, g_staleAt{};
std::uint64_t     g_ownTalks = 0, g_heardTalks = 0, g_holds = 0, g_valuesTold = 0, g_valuesHeard = 0, g_valuesSet = 0;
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

void push(StoryKind kind, std::uint32_t a, std::uint32_t b, float value) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 256) g_out.push_back({kNoPlayer, kind, a, b, value});
}

RE::Actor* actorOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    return actor && !actor->IsDeleted() ? actor : nullptr;
}

std::uint32_t baseOf(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    return base ? base->GetFormID() : 0u;
}

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    const auto name = base ? RE::TESFullName::GetFullName(*base) : std::string_view{};
    return name.empty() ? std::string() : std::string(name);
}

std::string nameOfBase(std::uint32_t baseId) {
    auto* form = baseId ? RE::TESForm::GetFormByID(baseId) : nullptr;
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::string() : std::string(name);
}

// Who our own character is talking with: the one the game's topic manager has as the
// speaker (in a talk with several NPCs that is whoever has the word). 0 = not known.
std::uint32_t ownPartner() {
    if (!g_canTopic) return 0;
    auto* topics = RE::MenuTopicManager::GetSingleton();
    if (!topics) return 0;
    for (const auto& handle : {topics->speaker, topics->lastSpeaker}) {
        const auto ref = handle.get();
        if (ref && ref->GetFormID() != kPlayerRef && ref->As<RE::Actor>()) return ref->GetFormID();
    }
    return 0;
}

bool talkMenuOpen() {
    auto* ui = RE::UI::GetSingleton();
    return ui && ui->GetMenuOpen("DialogueMenu");
}

// ---- NPCs the host keeps standing for a guest's talk --------------------------------

std::filesystem::path heldFile() { return diag::logFolder() / "session-held.txt"; }

void writeHeld() {
    std::vector<std::uint32_t> ids;
    for (const auto& [player, o] : g_others)
        if (o.held && o.npc) ids.push_back(o.npc);
    std::error_code ec;
    if (ids.empty()) {
        std::filesystem::remove(heldFile(), ec);
        return;
    }
    std::ofstream out(heldFile(), std::ios::trunc);
    for (const auto id : ids) out << std::format("{:08X}\n", id);
}

void hold(Other& o, bool on, const char* why) {
    if (o.held == on) return;
    auto* actor = actorOf(o.npc);
    if (on) {
        // Not one that fights or lies dead, and not one the game itself keeps somewhere
        // (sitting, tied up): only one that could walk off.
        if (!actor || actor->IsDead(false) || actor->IsInCombat() || static_cast<int>(actor->DoGetSitSleepState()) != 0) return;
        if (!scriptRestrain(actor, true)) return;
        o.held = true;
        o.heldSince = clock::now();
        ++g_holds;
    } else {
        o.held = false;
        if (actor) scriptRestrain(actor, false);
    }
    writeHeld();
    if (logNow())
        LOG_I(Sync, "talks: {:08X} '{}' {} ({})", o.npc, nameOfRef(actor),
              on ? "is kept standing where it is while the talk lasts" : "may walk again", why);
}

// Tells furniture.h which of our NPCs are spoken for.
void publishLocks() {
    std::vector<furniture::User> users;
    if (g_lock)
        for (const auto& [player, o] : g_others)
            if (o.npc) users.push_back({kInvalidNetId, o.npc, o.who});
    furniture::setTalkers(users);
}

void endOther(std::uint8_t player, const char* why) {
    const auto it = g_others.find(player);
    if (it == g_others.end()) return;
    hold(it->second, false, why);
    if (logNow()) LOG_I(Sync, "talks: {}'s talk with {:08X} is over ({})", it->second.who, it->second.npc, why);
    g_others.erase(it);
    publishLocks();
}

// ---- global variables ------------------------------------------------------------------

bool skippedValue(RE::TESGlobal* g) {
    if ((g->formFlags & kConstantGlobal) != 0) return true;
    const auto ed = lower(g->formEditorID.c_str());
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

// Our own game's global variables: what changed since the last look, and, when a talk of
// ours is on or just over, the others are told.
void lookAtValues(clock::time_point now) {
    const bool first = g_valueSeen.empty();
    const bool talking = g_own.on || (g_own.endedAt != clock::time_point{} && now - g_own.endedAt < kValueTail);
    int told = 0;
    for (auto* g : g_globals) {
        const auto id = g->GetFormID();
        const float v = g->value;
        if (first) {
            g_valueSeen.emplace(id, v);
            continue;
        }
        auto& seen = g_valueSeen[id];
        if (seen == v || (v != v && seen != seen)) continue;
        const float before = seen;
        seen = v;
        if (!talking || v != v || told >= 40 || skippedValue(g)) continue;
        ++told;
        ++g_valuesTold;
        push(StoryKind::WorldValue, id, 0, v);
        if (logNow())
            LOG_I(Sync, "talks: our talk set the game's variable {} ({:08X}) from {} to {}; the others are told",
                  g->formEditorID.c_str(), id, before, v);
    }
}

void setValue(const StoryEvent& e, const std::string& who) {
    auto* g = RE::TESForm::GetFormByID<RE::TESGlobal>(e.a);
    if (!g) {
        if (logNow()) LOG_W(Sync, "talks: {} set the game's variable {:08X}, which our game doesn't have; skipped", who, e.a);
        return;
    }
    ++g_valuesHeard;
    if (skippedValue(g)) return;
    // What the others already know needs no word back.
    g_valueSeen[e.a] = e.value;
    if (g->value == e.value) return;
    const float before = g->value;
    // The console's "set" also marks it as changed, so it is in our save too.
    const std::string ed = g->formEditorID.c_str();
    if (!ed.empty()) intro_skip::runConsole(std::format("set {} to {:.4f}", ed, e.value));
    if (g->value != e.value) g->value = e.value;
    ++g_valuesSet;
    if (logNow())
        LOG_I(Sync, "talks: {} set the game's variable {} ({:08X}) to {} in a talk; ours was {}, now the same", who, ed, e.a,
              e.value, before);
}

// ---- our own talk -----------------------------------------------------------------------

void lookAtOwn(clock::time_point now) {
    const bool on = talkMenuOpen() && !load_watch::loading();
    if (!on) {
        if (g_own.on) {
            const bool weHost = g_weHost;
            push(StoryKind::TalkEnded, npcs::hostIdOf(g_own.npc, weHost), 0, 0.f);
            if (logNow()) LOG_I(Sync, "talks: our talk with {:08X} is over; the others are told", g_own.npc);
            g_own = {};
            g_own.endedAt = now;
        }
        return;
    }
    const auto partner = ownPartner();
    const bool began = !g_own.on;
    // Whoever has the word in a talk with several NPCs: the one we were talking to stays
    // ours until another one is known.
    const bool changed = partner && partner != g_own.npc;
    if (changed) g_own.npc = partner;
    if (began) ++g_ownTalks;
    g_own.on = true;
    if (!began && !changed && now - g_own.toldAt < kTellAgain) return;
    g_own.toldAt = now;
    auto* actor = actorOf(g_own.npc);
    const bool weHost = g_weHost;
    push(StoryKind::TalkBegan, npcs::hostIdOf(g_own.npc, weHost), baseOf(actor), 0.f);
    if ((began || changed) && logNow())
        LOG_I(Sync, "talks: our character talks to {:08X} '{}'; the others are told ({})", g_own.npc, nameOfRef(actor),
              g_canTopic ? (g_own.npc ? "from the game's topic manager" : "the topic manager names nobody yet")
                         : "no address for the topic manager: they hear that we talk, not to whom");
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncTalks;
    g_lock = s.talkLock;
    g_hold = s.talkHold;
    g_notice = s.talkNotice;
    g_values = s.talkWorldValues;
    std::scoped_lock lock(g_mtx);
    g_skip.clear();
    for (const auto& v : s.talkValueSkip) g_skip.push_back(lower(v));
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "talks: sync_talks 0; a talk with an NPC is not shown to or shared with the others");
        return;
    }
    const auto id = RE::ID::MenuTopicManager::Singleton;
    g_canTopic = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
    if (auto* data = RE::TESDataHandler::GetSingleton())
        for (auto* g : data->GetFormArray<RE::TESGlobal>())
            if (g) g_globals.push_back(g);
    LOG_I(Sync, "talks: watching our own talks (sync_talks = 1; who we talk to {}); one player per NPC {}, the host keeps the "
                "NPC standing {}, {} global variables watched for what a talk changes ({})",
          g_canTopic.load() ? "from the game's topic manager" : "NOT known: no address for the topic manager",
          g_lock.load() ? "on" : "off", g_hold.load() ? "on" : "off", g_globals.size(), g_values.load() ? "on" : "off");
}

void afterLoad() {
    std::vector<std::uint32_t> ids;
    std::ifstream in(heldFile());
    std::string   line;
    while (std::getline(in, line)) {
        try {
            if (!line.empty()) ids.push_back(static_cast<std::uint32_t>(std::stoul(line, nullptr, 16)));
        } catch (...) {
        }
    }
    if (ids.empty()) return;
    std::scoped_lock lock(g_mtx);
    g_staleHeld = std::move(ids);
    g_staleDue = true;
}

void setHost(bool host) { g_weHost = host; }

std::vector<StoryEvent> take() {
    g_active = true;
    std::vector<StoryEvent> out;
    std::scoped_lock        lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const StoryEvent& e, const std::string& who) {
    if (!g_on) return;
    if (e.kind == StoryKind::WorldValue) {
        if (g_values) setValue(e, who.empty() ? std::string("earlier in the session someone") : who);
        return;
    }
    if (e.kind == StoryKind::TalkEnded) {
        endOther(e.player, "its player says so");
        return;
    }
    if (e.kind != StoryKind::TalkBegan) return;
    const auto now = clock::now();
    const bool weHost = g_weHost;
    const auto ours = e.a ? npcs::ourIdOf(e.a, weHost) : 0u;
    auto [it, added] = g_others.try_emplace(e.player);
    auto& o = it->second;
    const bool changed = added || o.npc != ours;
    if (changed && !added) hold(o, false, "its player talks to someone else now");
    o.who = who.empty() ? std::string("Another player") : who;
    o.until = now + kRunsOut;
    if (!changed) return;
    o.npc = ours;
    ++g_heardTalks;
    auto* actor = actorOf(ours);
    auto  name = nameOfRef(actor);
    if (name.empty()) name = nameOfBase(e.b);
    if (g_notice) {
        const auto text = name.empty() ? std::format("{} is talking to someone", o.who)
                                       : std::format("{} is talking to {}", o.who, name);
        RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
    }
    if (logNow())
        LOG_I(Sync, "talks: {} talks to {:08X} '{}' (ours {:08X}{}){}", o.who, e.a, name, ours,
              actor ? "" : ", not in our game right now",
              g_lock && ours ? "; ours can't be talked to meanwhile" : "");
    // The host's game runs the NPC for everyone.
    if (weHost && g_hold) hold(o, true, "a guest talks to it");
    publishLocks();
}

void onFrame() {
    const auto now = clock::now();
    // NPCs a save from an earlier session kept held: let go a few seconds after the load.
    if (g_staleDue.load(std::memory_order_relaxed) && !load_watch::loading()) {
        if (g_staleAt == clock::time_point{}) {
            g_staleAt = now + seconds(5);
        } else if (now >= g_staleAt) {
            g_staleAt = {};
            g_staleDue = false;
            std::vector<std::uint32_t> ids;
            {
                std::scoped_lock lock(g_mtx);
                ids.swap(g_staleHeld);
            }
            for (const auto id : ids) {
                bool ours = false;
                for (const auto& [player, o] : g_others) ours = ours || (o.held && o.npc == id);
                if (ours) continue;
                auto* actor = actorOf(id);
                if (actor) scriptRestrain(actor, false);
                LOG_I(Sync, "talks: {:08X} was kept standing for a talk when this save was made; {}", id,
                      actor ? "let go" : "not in this game");
            }
            writeHeld();
        }
    }
    if (!g_on || !g_active) return;
    if (now - g_lookAt >= kLook) {
        g_lookAt = now;
        lookAtOwn(now);
        // Talks nobody ended, and NPCs held for too long.
        std::vector<std::uint8_t> over;
        for (auto& [player, o] : g_others) {
            if (now >= o.until) over.push_back(player);
            else if (o.held && now - o.heldSince > kHoldLongest) hold(o, false, "the talk has lasted very long");
            else if (o.held)
                if (auto* actor = actorOf(o.npc); actor && actor->IsInCombat()) hold(o, false, "a fight broke out");
        }
        for (const auto player : over) endOther(player, "nothing heard of it for a while");
    }
    if (g_values && now - g_valueAt >= kValueLook) {
        g_valueAt = now;
        // Behind a loading screen may stand another save with its own values: no news.
        if (load_watch::loading()) g_valueSeen.clear();
        else lookAtValues(now);
    }
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        if (g_ownTalks || g_heardTalks || g_valuesTold || g_valuesHeard)
            LOG_I(Sync, "talks: so far {} talks of ours told, {} of others heard ({} going on now, {} NPCs kept standing in all); "
                        "variables: {} of ours told, {} heard, {} set here",
                  g_ownTalks, g_heardTalks, g_others.size(), g_holds, g_valuesTold, g_valuesHeard, g_valuesSet);
    }
}

void clear() {
    g_active = false;
    for (auto& [player, o] : g_others) hold(o, false, "session over");
    g_others.clear();
    publishLocks();
    g_own = {};
    g_valueSeen.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::talks
