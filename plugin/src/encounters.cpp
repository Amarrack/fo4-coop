#include "encounters.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "npcs.h"
#include "triggers.h"

namespace wp::plugin::encounters {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint16_t kFlagRunning = 0x0001;   // QuestFlag: the quest is running
constexpr std::size_t   kAcceptVisitor = 0x4D;   // BGSStoryManagerTreeForm::AcceptVisitor
constexpr int           kStartTries = 3;

std::atomic<bool> g_on{true}, g_mirror{true}, g_installed{false}, g_hooked{false}, g_guest{false}, g_host{false};
std::atomic<int>  g_skipCode{0};  // encounter_skip_code: what "passed over, go on" is to the story manager
std::atomic<int>  g_passedOver{0}, g_offered{0}, g_hookLogs{0};

std::mutex                        g_mtx;      // g_allowed, g_out, g_debug
std::unordered_set<std::uint32_t> g_allowed;  // guest: the host's encounters; the story manager may start these
std::vector<Encounter>            g_out;
std::vector<std::string>          g_debug;

// Game thread only from here.
std::vector<RE::TESQuest*> g_quests;  // every random-encounter quest of the game

struct Told {  // host: what the guests were told about one running encounter
    bool                       running = false;
    std::uint32_t              trigger = 0;
    std::vector<EncounterRole> roles;
    clock::time_point          sentAt{};
};
std::unordered_map<std::uint32_t, Told> g_told;

struct Wanted {  // guest: one of the host's encounters
    std::uint32_t              trigger = 0;
    std::vector<EncounterRole> roles;
    clock::time_point          heardAt{}, nextTry{}, pairAt{};
    int                        tries = 0;
    bool                       runningHere = false, ranHere = false, gaveUpLogged = false, noBoxLogged = false;
    std::size_t                pairedActors = 0, pairedThings = 0, unpaired = 0;
    bool                       rolesNew = true;
};
std::unordered_map<std::uint32_t, Wanted> g_wanted;
clock::time_point g_lookAt{};
int g_started = 0, g_startedHere = 0, g_failedHere = 0, g_logs = 0;

const char* editorId(RE::TESQuest* q) {
    const char* ed = q ? q->formEditorID.c_str() : nullptr;
    return ed ? ed : "";
}

std::string nameOf(RE::TESQuest* q) {
    if (!q) return "?";
    const auto name = RE::TESFullName::GetFullName(*q);
    return name.empty() ? std::format("{} ({:08X})", editorId(q), q->GetFormID())
                        : std::format("'{}' ({} {:08X})", name, editorId(q), q->GetFormID());
}

bool running(RE::TESQuest* q) { return q && (q->data.flags & kFlagRunning) != 0; }

// Which references fill the quest's roles right now, in one order on every PC: by role
// number, then by place within the role (a group role holds several).
std::vector<EncounterRole> rolesOf(RE::TESQuest* q) {
    std::vector<EncounterRole> out;
    if (!q) return out;
    // One reference per role, by the game's own lookup.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> single;  // role number, reference
    for (auto* a : q->aliases) {
        if (!a) continue;
        std::uint32_t id = 0;
        if (const auto ref = q->GetAliasedRef(a->aliasID).get()) id = ref->GetFormID();
        single.emplace_back(a->aliasID, id);
    }
    // Every reference of every role, from the quest's own table (one list per role, in the
    // roles' order). Only believed where it agrees with the lookup above.
    bool tableOk = false;
    std::vector<EncounterRole> table;
    q->aliasAccessLock.lock_read();
    if (q->aliasedHandles.size() == q->aliases.size()) {
        tableOk = true;
        std::size_t s = 0;
        for (std::uint32_t i = 0; i < q->aliases.size(); ++i) {
            auto* a = q->aliases[i];
            if (!a) continue;
            const auto& list = q->aliasedHandles[i];
            std::uint32_t first = 0;
            std::uint16_t index = 0;
            for (const auto& h : list) {
                if (const auto ref = h.get()) {
                    if (index == 0) first = ref->GetFormID();
                    if (table.size() < kMaxEncounterRoles) table.push_back({a->aliasID, index, ref->GetFormID()});
                }
                ++index;
            }
            if (s < single.size() && single[s].second && single[s].second != first) tableOk = false;
            ++s;
        }
    }
    q->aliasAccessLock.unlock_read();
    if (tableOk) {
        out = std::move(table);
    } else {
        for (const auto& [alias, ref] : single)
            if (ref && out.size() < kMaxEncounterRoles) out.push_back({alias, 0, ref});
    }
    std::sort(out.begin(), out.end(), [](const EncounterRole& a, const EncounterRole& b) {
        return a.alias != b.alias ? a.alias < b.alias : a.index < b.index;
    });
    return out;
}

bool allowed(std::uint32_t quest) {
    std::scoped_lock lock(g_mtx);
    return g_allowed.count(quest) != 0;
}

// The story manager offers a quest the event it is working on: the quest starts if its
// own conditions hold and its roles can be filled. On a guest a random-encounter quest the
// host's game isn't running is passed over, so the box's script can only get the host's.
struct VisitHook {
    static std::int32_t thunk(RE::TESQuest* q, void* visitor) {
        if (!g_on.load(std::memory_order_relaxed) || !q || !isEncounterQuestId(editorId(q))) return original(q, visitor);
        if (g_guest.load(std::memory_order_relaxed) && triggers::encountersHostOnly() && !allowed(q->GetFormID())) {
            ++g_passedOver;
            if (g_hookLogs++ < 60)
                LOG_D(Sync, "encounters: the story manager offered {} in our game; the host's game isn't running it, "
                            "passed over (answer {})",
                      nameOf(q), g_skipCode.load());
            return g_skipCode.load();
        }
        const auto before = q->data.flags;
        const auto result = original(q, visitor);
        ++g_offered;
        if (g_hookLogs++ < 400)
            LOG_I(Sync, "encounters: the story manager offered {} here: answer {}, quest flags {:04X} -> {:04X} ({})",
                  nameOf(q), result, before, q->data.flags,
                  running(q) && !(before & kFlagRunning) ? "it STARTED" : running(q) ? "it runs already" : "not started");
        return result;
    }
    static inline REL::Relocation<decltype(thunk)> original;
};

void publish() {
    std::size_t hereToo = 0;
    for (const auto& [id, w] : g_wanted) hereToo += w.runningHere ? 1 : 0;
    std::scoped_lock lock(g_mtx);
    g_debug = {std::format("encounters: mirror {} (hook {}); host: {} told to guests; guest: {} of the host's known, {} run "
                           "here too, {} started here, {} could not be started, {} others passed over",
                           g_mirror.load() ? "on" : "off", g_hooked.load() ? "in" : "NOT in", g_started, g_wanted.size(),
                           hereToo, g_startedHere, g_failedHere, g_passedOver.load())};
}

void send(std::uint32_t quest, const Told& t) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 64) g_out.push_back(Encounter{quest, t.trigger, t.running, t.roles});
}

// Host: which of our random-encounter quests run, and who fills their roles.
void lookHost(clock::time_point now) {
    for (auto* q : g_quests) {
        const auto id = q->GetFormID();
        if (!running(q)) {
            const auto it = g_told.find(id);
            if (it == g_told.end()) continue;
            LOG_I(Sync, "encounters: our random encounter {} is over; the guests are told", nameOf(q));
            it->second.running = false;
            it->second.roles.clear();
            send(id, it->second);
            g_told.erase(it);
            publish();
            continue;
        }
        auto roles = rolesOf(q);
        auto& t = g_told[id];
        const bool isNew = !t.running;
        if (!t.trigger) {
            for (const auto& r : roles) {
                auto* form = RE::TESForm::GetFormByID(r.ref);
                auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
                if (ref && !ref->As<RE::Actor>() && triggers::isEncounterBox(ref)) {
                    t.trigger = r.ref;
                    break;
                }
            }
        }
        const bool changed = isNew || roles != t.roles;
        if (!changed && now - t.sentAt < std::chrono::seconds(5)) continue;
        if (isNew) {
            ++g_started;
            std::size_t actors = 0;
            for (const auto& r : roles) {
                auto* form = RE::TESForm::GetFormByID(r.ref);
                actors += form && form->As<RE::Actor>() ? 1 : 0;
            }
            LOG_I(Sync, "encounters: our game runs random encounter {} (stage {}, flags {:04X}), started from box {}; "
                        "{} references fill its roles ({} actors). Every guest's game is to run the same one",
                  nameOf(q), q->currentStage, q->data.flags,
                  t.trigger ? std::format("{:08X}", t.trigger) : std::string("UNKNOWN (no role holds a random-encounter box)"),
                  roles.size(), actors);
            publish();
        } else if (changed && g_logs++ < 200) {
            LOG_D(Sync, "encounters: {}: its roles changed ({} references now, box {:08X}); the guests are told",
                  nameOf(q), roles.size(), t.trigger);
        }
        t.running = true;
        t.roles = std::move(roles);
        t.sentAt = now;
        send(id, t);
    }
}

// Guest: our references of the same roles as the host's are the host's.
void pairRoles(RE::TESQuest* q, Wanted& w) {
    const auto ours = rolesOf(q);
    std::map<std::pair<std::uint32_t, std::uint16_t>, std::uint32_t> mine;
    for (const auto& r : ours) mine[{r.alias, r.index}] = r.ref;
    std::size_t actors = 0, things = 0, unpaired = 0;
    for (const auto& r : w.roles) {
        const auto it = mine.find({r.alias, r.index});
        if (it == mine.end() || !it->second) {
            ++unpaired;
            continue;
        }
        auto* form = RE::TESForm::GetFormByID(it->second);
        const bool actor = form && form->As<RE::Actor>();
        if (it->second != r.ref) npcs::pair(r.ref, it->second);
        ++(actor ? actors : things);
    }
    if (actors != w.pairedActors || things != w.pairedThings || unpaired != w.unpaired) {
        w.pairedActors = actors;
        w.pairedThings = things;
        w.unpaired = unpaired;
        LOG_I(Sync, "encounters: {}: of the host's {} role references, ours match {} actors and {} things (the same "
                    "role in our game); {} have none here{}",
              nameOf(q), w.roles.size(), actors, things, unpaired,
              unpaired ? " (shown as copies if they are actors)" : "");
    }
}

void forget(std::uint32_t quest, Wanted& w) {
    if (w.trigger) triggers::holdEncounterBox(w.trigger);
    std::scoped_lock lock(g_mtx);
    g_allowed.erase(quest);
}

void lookGuest(clock::time_point now) {
    for (auto it = g_wanted.begin(); it != g_wanted.end();) {
        auto& w = it->second;
        auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(it->first);
        if (!q || now - w.heardAt > std::chrono::seconds(25)) {
            if (q) LOG_I(Sync, "encounters: the host said nothing about {} for 25 s; taken as over", nameOf(q));
            forget(it->first, w);
            it = g_wanted.erase(it);
            publish();
            continue;
        }
        if (running(q)) {
            if (!w.runningHere) {
                w.runningHere = w.ranHere = true;
                if (w.tries > 0) ++g_startedHere;
                LOG_I(Sync, "encounters: the host's random encounter {} runs in our game too now (stage {}, flags "
                            "{:04X}{}): its characters have their lines and trade here, and what it sets up is here",
                      nameOf(q), q->currentStage, q->data.flags,
                      w.tries > 0 ? std::format(", started on try {}", w.tries) : std::string(", it ran here already"));
                w.rolesNew = true;
                publish();
            }
            if (w.rolesNew || now >= w.pairAt) {
                w.rolesNew = false;
                w.pairAt = now + std::chrono::seconds(1);
                pairRoles(q, w);
            }
        } else if (w.runningHere) {
            w.runningHere = false;
            LOG_I(Sync, "encounters: {} is over in our game (the host's still runs)", nameOf(q));
            publish();
        } else if (!w.ranHere && g_mirror && g_hooked) {
            if (!w.trigger) {
                if (!w.noBoxLogged)
                    LOG_W(Sync, "encounters: the host runs {} but could not say from which box; not started here, "
                                "only its actors are shown",
                          nameOf(q));
                w.noBoxLogged = true;
            } else if (w.tries < kStartTries && now >= w.nextTry) {
                ++w.tries;
                w.nextTry = now + std::chrono::seconds(8);
                std::string said;
                const bool done = triggers::releaseEncounterBox(w.trigger, w.tries > 1, said);
                if (!done) --w.tries;  // the place isn't loaded here yet: not a try
                if (done || g_logs++ < 200)
                    LOG_I(Sync, "encounters: the host runs {} from box {:08X}; {} (try {} of {}): {}", nameOf(q), w.trigger,
                          done ? "our game is to start the same one, and no other" : "not started here yet", w.tries,
                          kStartTries, said);
            } else if (w.tries >= kStartTries && now >= w.nextTry && !w.gaveUpLogged) {
                w.gaveUpLogged = true;
                ++g_failedHere;
                LOG_W(Sync, "encounters: {} did NOT start in our game after {} tries (flags {:04X}, stage {}; {} other "
                            "random-encounter quests were passed over meanwhile). Only its actors are shown here, "
                            "without their lines and trade (if nothing at all starts: encounter_skip_code)",
                      nameOf(q), kStartTries, q->data.flags, q->currentStage, g_passedOver.load());
                publish();
            }
        }
        ++it;
    }
}

}  // namespace

bool isEncounterQuestId(const char* ed) {
    return ed && ed[0] == 'R' && ed[1] == 'E' && ed[2] >= 'A' && ed[2] <= 'Z';
}

void configure(const Settings& s) {
    g_on = s.encounterSync;
    g_mirror = s.encounterMirror;
    g_skipCode = s.encounterSkipCode;
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on || !g_mirror) {
        LOG_I(Sync, "encounters: {}; a guest's game doesn't run the host's random encounters (their actors are shown, "
                    "without lines and trade)",
              g_on ? "encounter_mirror 0" : "encounter_sync 0");
        return;
    }
    if (auto* data = RE::TESDataHandler::GetSingleton()) {
        for (auto* q : data->GetFormArray<RE::TESQuest>())
            if (q && isEncounterQuestId(editorId(q))) g_quests.push_back(q);
    }
    REL::Relocation<std::uintptr_t> vtbl{RE::VTABLE::TESQuest[0]};
    VisitHook::original = vtbl.write_vfunc(kAcceptVisitor, VisitHook::thunk);
    g_hooked = true;
    LOG_I(Sync, "encounters: {} random-encounter quests known; the story manager's offer of a quest is hooked (TESQuest "
                "vtable slot {:X}, answer {} = passed over): a guest's game starts the host's encounter and no other",
          g_quests.size(), kAcceptVisitor, g_skipCode.load());
    publish();
}

void setRole(bool guest, bool host) {
    g_guest = guest;
    g_host = host;
}

std::vector<Encounter> take() {
    std::scoped_lock lock(g_mtx);
    std::vector<Encounter> out;
    out.swap(g_out);
    return out;
}

void apply(const Encounter& e) {
    if (!g_on) return;
    auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(e.quest);
    if (!q) {
        LOG_W(Sync, "encounters: the host runs random encounter {:08X}, which our game doesn't have", e.quest);
        return;
    }
    const auto it = g_wanted.find(e.quest);
    if (!e.running) {
        if (it == g_wanted.end()) return;
        LOG_I(Sync, "encounters: the host's random encounter {} is over{}", nameOf(q),
              running(q) ? " (ours ends by itself when its place unloads)" : "");
        forget(e.quest, it->second);
        g_wanted.erase(it);
        publish();
        return;
    }
    const bool isNew = it == g_wanted.end();
    auto& w = g_wanted[e.quest];
    if (isNew) {
        {
            std::scoped_lock lock(g_mtx);
            g_allowed.insert(e.quest);
        }
        LOG_I(Sync, "encounters: the host's game runs random encounter {} from box {} ({} role references){}", nameOf(q),
              e.trigger ? std::format("{:08X}", e.trigger) : std::string("unknown"), e.roles.size(),
              running(q) ? "; ours runs it already" : "");
        publish();
    }
    if (e.trigger) w.trigger = e.trigger;
    if (w.roles != e.roles) {
        w.roles = e.roles;
        w.rolesNew = true;
    }
    w.heardAt = clock::now();
}

bool mirrored(std::uint32_t quest) {
    const auto it = g_wanted.find(quest);
    return it != g_wanted.end() && it->second.runningHere;
}

void onFrame() {
    if (!g_on || !g_installed) return;
    const bool guest = g_guest, host = g_host;
    if (!guest && !host) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;  // loading, main menu
    const auto now = clock::now();
    if (now < g_lookAt) return;
    g_lookAt = now + std::chrono::milliseconds(guest ? 250 : 500);
    if (host && g_mirror) lookHost(now);
    else if (guest) lookGuest(now);
}

void clear() {
    for (auto& [id, w] : g_wanted)
        if (w.trigger) triggers::holdEncounterBox(w.trigger);
    g_wanted.clear();
    g_told.clear();
    {
        std::scoped_lock lock(g_mtx);
        g_allowed.clear();
        g_out.clear();
    }
    publish();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::encounters
