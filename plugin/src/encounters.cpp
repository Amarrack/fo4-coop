#include "encounters.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "intro_skip.h"
#include "npcs.h"
#include "triggers.h"

namespace wp::plugin::encounters {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint16_t kFlagRunning = 0x0001;   // QuestFlag: the quest is running
constexpr std::size_t   kAcceptVisitor = 0x4D;   // BGSStoryManagerTreeForm::AcceptVisitor
constexpr int           kStartTries = 3;

std::atomic<bool> g_on{true}, g_mirror{true}, g_installed{false}, g_hooked{false}, g_guest{false}, g_host{false};
std::atomic<bool> g_hostQuests{true};  // host_quests: settlement attacks and radiant quests are the host's to start
std::atomic<int>  g_skipCode{0};  // encounter_skip_code: what "passed over, go on" is to the story manager
std::atomic<int>  g_passedOver{0}, g_offered{0}, g_hookLogs{0};

std::mutex                        g_mtx;      // g_allowed, g_out, g_debug
std::unordered_set<std::uint32_t> g_allowed;  // guest: the host's encounters; the story manager may start these
std::vector<Encounter>            g_out;
std::vector<std::string>          g_debug;

// Game thread only from here.
std::vector<RE::TESQuest*> g_quests;  // every random-encounter quest of the game, and every other host-rolled one
// The other quests only the host's game may start (host_quest_names: settlement attacks,
// the Minutemen's radiant quests). Filled once in install(), only read afterwards (the
// story manager's thread reads it too).
std::unordered_set<std::uint32_t> g_hostRolled;
std::vector<std::string>          g_hostPatterns;  // under g_mtx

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
    bool                       otherLogged = false;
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

// "Workshop*Attack*" against an editor ID, letter case ignored; * stands for anything.
bool glob(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = t;
        } else if (p < pattern.size() && lower(pattern[p]) == lower(text[t])) {
            ++p;
            ++t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

bool hostRolled(RE::TESQuest* q) { return q && g_hostRolled.count(q->GetFormID()) != 0; }

const char* kindOf(RE::TESQuest* q) { return hostRolled(q) ? "settlement attack or radiant quest" : "random encounter"; }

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
        if (!g_on.load(std::memory_order_relaxed) || !q) return original(q, visitor);
        const bool other = hostRolled(q);
        if (!other && !isEncounterQuestId(editorId(q))) return original(q, visitor);
        if (g_guest.load(std::memory_order_relaxed) && (other || triggers::encountersHostOnly()) && !allowed(q->GetFormID())) {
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
            LOG_I(Sync, "encounters: our game runs {} {} (stage {}, flags {:04X}), started from box {}; "
                        "{} references fill its roles ({} actors). Every guest's game is to run the same one",
                  kindOf(q), nameOf(q), q->currentStage, q->data.flags,
                  t.trigger ? std::format("{:08X}", t.trigger)
                            : std::string(hostRolled(q) ? "none (not a box's)" : "UNKNOWN (no role holds a random-encounter box)"),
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

// Guest: a settlement attack the host's game runs is asked of our own game too, the way the
// game's own settlement script asks for one (WorkshopParentScript.TriggerAttack on the same
// workbench): the story manager then may only pick the host's quest. Its attackers are
// paired with the host's by role, like a random encounter's. Any other host-rolled quest
// (a Minutemen radiant quest) is not started here: its stages come over the quest sync.
void startHostRolled(RE::TESQuest* q, Wanted& w, clock::time_point now) {
    std::string_view ed = editorId(q);
    const bool attack = glob("*Attack*", ed);
    if (!attack) {
        if (!w.otherLogged)
            LOG_I(Sync, "encounters: the host's game runs {}; our game may start it now too (it never starts one of its "
                        "own); until it does, its actors are shown as the host's and its stages come over the quest sync",
                  nameOf(q));
        w.otherLogged = true;
        return;
    }
    if (w.tries >= 2 || now < w.nextTry) {
        if (w.tries >= 2 && now >= w.nextTry && !w.gaveUpLogged) {
            w.gaveUpLogged = true;
            ++g_failedHere;
            LOG_W(Sync, "encounters: the host's settlement attack {} did NOT start in our game after 2 tries; its "
                        "attackers are shown as the host's actors, without our own game's quest",
                  nameOf(q));
        }
        return;
    }
    std::uint32_t bench = 0;
    for (const auto& r : w.roles) {
        if (r.ref >= 0xFF000000u) continue;
        auto* form = RE::TESForm::GetFormByID(r.ref);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (ref && !ref->As<RE::Actor>() && ref->extraList && ref->extraList->HasType(RE::EXTRA_DATA_TYPE::kWorkshop)) {
            bench = r.ref;
            break;
        }
    }
    if (!bench) {
        if (!w.noBoxLogged)
            LOG_I(Sync, "encounters: the host's settlement attack {} names no workbench among its {} roles (yet); not "
                        "started here",
                  nameOf(q), w.roles.size());
        w.noBoxLogged = true;
        return;
    }
    ++w.tries;
    w.nextTry = now + std::chrono::seconds(10);
    const auto cmd = std::format("cqf WorkshopParent \"WorkshopParentScript.TriggerAttack\" {:08X} 50", bench);
    intro_skip::runConsole(cmd);
    LOG_I(Sync, "encounters: the host's game runs settlement attack {} at workbench {:08X}; our game is asked for an "
                "attack there (try {} of 2: {}), and may only start that one",
          nameOf(q), bench, w.tries, cmd);
}

void lookGuest(clock::time_point now) {
    for (auto it = g_wanted.begin(); it != g_wanted.end();) {
        auto& w = it->second;
        auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(it->first);
        if (!q || now - w.heardAt > std::chrono::seconds(25)) {
            if (q) LOG_I(Sync, "encounters: the host said nothing about {} {} for 25 s; taken as over", kindOf(q), nameOf(q));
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
            if (!w.trigger && hostRolled(q)) {
                startHostRolled(q, w, now);
            } else if (!w.trigger) {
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
    g_hostQuests = s.hostQuests;
    std::scoped_lock lock(g_mtx);
    g_hostPatterns = s.hostQuestNames;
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
        std::string names;
        std::vector<std::string> patterns;
        {
            std::scoped_lock lock(g_mtx);
            patterns = g_hostPatterns;
        }
        for (auto* q : data->GetFormArray<RE::TESQuest>()) {
            if (!q) continue;
            if (isEncounterQuestId(editorId(q))) {
                g_quests.push_back(q);
                continue;
            }
            if (!g_hostQuests) continue;
            for (const auto& pattern : patterns) {
                if (pattern.empty() || !glob(pattern, editorId(q))) continue;
                g_quests.push_back(q);
                g_hostRolled.insert(q->GetFormID());
                if (names.size() < 1500) names += std::format(" {}", editorId(q));
                break;
            }
        }
        if (g_hostQuests)
            LOG_I(Sync, "encounters: {} quests are the host's game's alone to start (host_quests = 1, host_quest_names): "
                        "settlement attacks and radiant quests. A guest's game passes them over unless the host's runs "
                        "them:{}",
                  g_hostRolled.size(), names.empty() ? " NONE FOUND (check host_quest_names)" : names);
        else
            LOG_I(Sync, "encounters: host_quests 0; every game rolls its own settlement attacks and radiant quests");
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
        LOG_W(Sync, "encounters: the host runs quest {:08X}, which our game doesn't have", e.quest);
        return;
    }
    const auto it = g_wanted.find(e.quest);
    if (!e.running) {
        if (it == g_wanted.end()) return;
        LOG_I(Sync, "encounters: the host's {} {} is over{}", kindOf(q), nameOf(q),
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
        LOG_I(Sync, "encounters: the host's game runs {} {} from box {} ({} role references){}", kindOf(q), nameOf(q),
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
