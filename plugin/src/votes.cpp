#include "votes.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "main_thread.h"
#include "overlay.h"

namespace wp::plugin::votes {
namespace {

using clock = std::chrono::steady_clock;

// TESQuest::SetStage (the library's ID::TESQuest::SetStage) and the three places of game
// 1.11.240 that call it, read from Fallout4.exe: the function a quest-stage item of a
// dialogue line or scene phase runs, and two in the Papyrus bindings (Quest.SetStage /
// SetCurrentStageID; the console's setstage goes the same way).
constexpr std::uint64_t kIdSetStage = 2207743;
struct Site {
    std::uint64_t                      id;
    std::ptrdiff_t                     offset;
    std::uint8_t                       after[5];  // the bytes behind the call
    std::size_t                        afterCount;
    const char*                        what;
};
const Site kSites[] = {
    {2206524, 0x37, {0x48, 0x8D, 0x54, 0x24, 0x50}, 5, "a line's or scene's own stage"},
    {2250908, 0xE0, {0x44, 0x0F, 0xB6, 0xE0}, 4, "a script (1)"},
    {2254380, 0xCF, {0x44, 0x0F, 0xB6, 0xF8}, 4, "a script (2)"},
};

std::atomic<bool> g_on{true}, g_ready{false}, g_session{false}, g_host{false};
std::atomic<int>  g_players{0};
std::atomic<int>  g_me{kNoPlayer};

struct Entry {
    std::string   quest;  // editor ID, lower case
    std::uint16_t stage = 0;
    std::string   group;
    bool          grant = false;  // not asked about: setting it settles its group (the fight is on already)
};
enum class HeldState { Asking, Voting, No };
struct HeldStage {
    std::string       text, group, name;
    HeldState         state = HeldState::Asking;
    clock::time_point retryAt{};
};
struct Vote {
    bool              open = false;
    std::uint32_t     id = 0, quest = 0;
    std::uint16_t     stage = 0;
    std::string       asker, text;
    int               yes = 0, no = 0, mine = -1;
    clock::time_point until{};
};

std::mutex g_mtx;  // everything below
std::vector<Entry>    g_entries;
std::set<std::string> g_yes;  // groups the party said yes to (or that are settled) this session
std::map<std::pair<std::uint32_t, std::uint16_t>, HeldStage> g_held;
Vote                  g_vote;
std::string           g_result;
clock::time_point     g_resultUntil{};
Out                   g_out;
int                   g_retrySeconds = 120, g_keyYes = 0x76, g_keyNo = 0x77;
bool                  g_keyYesWas = false, g_keyNoWas = false;  // game thread
std::uint64_t         g_heldCount = 0, g_passed = 0, g_votes = 0, g_yesCount = 0, g_noCount = 0;

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    std::size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

// "EditorID:stage" or "EditorID:stage:group".
bool parse(const std::string& text, bool grant, Entry& out) {
    const auto a = text.find(':');
    if (a == std::string::npos || a == 0) return false;
    const auto b = text.find(':', a + 1);
    const auto stageText = trim(text.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1));
    if (stageText.empty() || !std::all_of(stageText.begin(), stageText.end(),
                                          [](unsigned char c) { return std::isdigit(c) != 0; }))
        return false;
    const unsigned long stage = std::strtoul(stageText.c_str(), nullptr, 10);
    if (stage > 0xFFFF) return false;
    out.quest = lower(trim(text.substr(0, a)));
    out.stage = static_cast<std::uint16_t>(stage);
    out.group = b == std::string::npos ? std::string() : lower(trim(text.substr(b + 1)));
    if (out.group.empty()) out.group = std::format("{}:{}", out.quest, out.stage);
    out.grant = grant;
    return !out.quest.empty();
}

// What the panel asks, for the choices we know. Anything else is named by its quest.
std::string textFor(const std::string& quest, std::uint16_t stage, RE::TESQuest* q) {
    struct Known {
        const char*   quest;
        std::uint16_t stage;
        const char*   text;
    };
    static const Known known[] = {
        {"instmassfusion", 30,
         "Use the Institute's relay to Mass Fusion. The Brotherhood of Steel becomes your enemy for good."},
        {"bos303", 20,
         "Take the Brotherhood's flight to Mass Fusion. Lifting off makes the Institute your enemy for good."},
        {"bos302b", 30, "Carry out the Brotherhood's order to wipe out the Railroad."},
        {"rrkickout", 100, "Turn on the Railroad. The Railroad becomes your enemy for good."},
        {"rr201", 780,
         "Arm the synths' uprising for the Railroad. The fight that follows makes the Institute your enemy for good."},
        {"mindestbos", 300,
         "Order the Minutemen's artillery to destroy the Prydwen. The Brotherhood of Steel becomes your enemy for good."},
    };
    for (const auto& k : known)
        if (quest == k.quest && stage == k.stage) return k.text;
    const auto name = q ? RE::TESFullName::GetFullName(*q) : std::string_view{};
    if (!name.empty()) return std::format("A choice in \"{}\" that cannot be undone (stage {}).", name, stage);
    return std::format("A story choice that cannot be undone ({} stage {}).", quest, stage);
}

const Entry* entryFor(const std::string& quest, std::uint16_t stage) {  // g_mtx held
    for (const auto& e : g_entries)
        if (e.stage == stage && e.quest == quest) return &e;
    return nullptr;
}

std::string editorIdLower(RE::TESQuest* q) {
    const char* ed = q ? q->formEditorID.c_str() : nullptr;
    return lower(ed ? ed : "");
}

void hud(std::string text) {
    main_thread::post([text = std::move(text)] { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); });
}

void showResult(std::string text) {  // g_mtx held
    g_result = std::move(text);
    g_resultUntil = clock::now() + std::chrono::seconds(8);
}

// Any thread (Papyrus runs on its own): is this stage held back for a vote?
bool hold(RE::TESQuest* q, std::uint16_t stage) {
    const auto quest = editorIdLower(q);
    if (quest.empty()) return false;
    std::scoped_lock lock(g_mtx);
    const Entry* e = entryFor(quest, stage);
    if (!e) return false;
    const auto id = q->GetFormID();
    if (e->grant) {
        if (g_yes.insert(e->group).second)
            LOG_I(Sync, "votes: {} stage {} is set by the game; choices of group '{}' are settled, no vote on them",
                  quest, stage, e->group);
        return false;
    }
    if (g_yes.count(e->group) || q->currentStage >= stage || g_players.load() < 2) {
        if (++g_passed <= 20)
            LOG_I(Sync, "votes: {} stage {} goes through ({})", quest, stage,
                  g_yes.count(e->group) ? "the party said yes" : q->currentStage >= stage ? "the quest is past it"
                                                                                           : "nobody else to ask");
        g_held.erase({id, stage});
        return false;
    }
    const auto now = clock::now();
    auto [it, fresh] = g_held.try_emplace({id, stage});
    auto& h = it->second;
    if (fresh) {
        h.text = textFor(quest, stage, q);
        h.group = e->group;
        h.name = quest;
        ++g_heldCount;
    }
    if (fresh || (h.state == HeldState::No && now >= h.retryAt)) {
        h.state = HeldState::Asking;
        g_out.asks.push_back({id, stage});
        LOG_I(Sync, "votes: {} ({:08X}) stage {} held back: the party votes first ({})", quest, id, stage, h.text);
        if (fresh) hud("A choice that cannot be undone: the party votes first.");
    }
    return true;
}

bool setStageThunk(RE::TESQuest* q, std::uint16_t stage) {
    if (g_session.load(std::memory_order_relaxed) && g_on.load(std::memory_order_relaxed) && q && hold(q, stage))
        return false;  // "not set", as for a stage the quest does not have
    return q->SetStage(stage);
}

bool bytesAre(std::uintptr_t at, const std::uint8_t* bytes, std::size_t count) {
    return std::memcmp(reinterpret_cast<const void*>(at), bytes, count) == 0;
}

// Game thread: sets stages the party said yes to (or that nobody is left to ask about).
void carryOut(const std::vector<std::pair<std::uint32_t, std::uint16_t>>& stages, const char* why) {
    for (const auto& [id, stage] : stages) {
        auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(id);
        if (!q) {
            LOG_W(Sync, "votes: quest {:08X} is gone; its stage {} is not set", id, stage);
            continue;
        }
        const auto before = q->currentStage;
        const bool ok = q->SetStage(stage);
        LOG_I(Sync, "votes: {} ({:08X}) stage {} set now ({}): the game says {}, the quest was at {} and is at {}",
              editorIdLower(q), id, stage, why, ok ? "done" : "not done", before, q->currentStage);
    }
}

std::string keyName(int vk) {
    if (vk >= 0x70 && vk <= 0x7B) return std::format("F{}", vk - 0x6F);
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) return std::string(1, static_cast<char>(vk));
    return std::format("key {:02X}", vk);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.partyVote;
    std::scoped_lock lock(g_mtx);
    g_retrySeconds = std::clamp(s.voteRetrySeconds, 0, 3600);
    g_keyYes = s.voteKeyYes > 0 ? s.voteKeyYes : 0x76;
    g_keyNo = s.voteKeyNo > 0 ? s.voteKeyNo : 0x77;
    g_entries.clear();
    std::size_t bad = 0;
    for (const auto& text : s.voteChoices) {
        Entry e;
        if (parse(text, false, e)) g_entries.push_back(std::move(e));
        else ++bad;
    }
    for (const auto& text : s.voteGrants) {
        Entry e;
        if (parse(text, true, e)) g_entries.push_back(std::move(e));
        else ++bad;
    }
    LOG_I(Sync, "votes: {} ({} choices on the list, {} entries not understood; {} s to vote, keys {} / {})",
          s.partyVote ? "on" : "off (party_vote = 0)", g_entries.size(), bad, s.voteSeconds, keyName(g_keyYes),
          keyName(g_keyNo));
}

void install(std::uint32_t gameVersionPacked) {
    if (gameVersionPacked != REL::Version(1, 11, 240, 0).pack()) {
        LOG_W(Core, "votes: the hooks are known for game 1.11.240 only; left out, story choices are not voted on");
        return;
    }
    const auto target = REL::ID(kIdSetStage).address();
    std::uintptr_t sites[std::size(kSites)] = {};
    bool known = true;
    for (std::size_t i = 0; i < std::size(kSites); ++i) {
        const auto site = REL::ID(kSites[i].id).address() + kSites[i].offset;
        const std::uint8_t call = 0xE8;
        bool ok = bytesAre(site, &call, 1) && bytesAre(site + 5, kSites[i].after, kSites[i].afterCount);
        if (ok) {
            std::int32_t rel = 0;
            std::memcpy(&rel, reinterpret_cast<const void*>(site + 1), sizeof(rel));
            ok = site + 5 + rel == target;
        }
        if (!ok) {
            LOG_W(Core, "votes: the call that sets a quest stage for {} is not where it is expected", kSites[i].what);
            known = false;
        }
        sites[i] = site;
    }
    auto& trampoline = REL::GetTrampoline();
    constexpr std::size_t kNeeded = std::size(kSites) * 14;  // a far jump each
    if (!known || trampoline.free_size() < kNeeded) {
        LOG_W(Core, "votes: hooks left out (calls as expected: {}, room for the jumps: {} of {} bytes); story "
                    "choices are not voted on",
              known, trampoline.free_size(), kNeeded);
        return;
    }
    for (const auto site : sites) trampoline.write_call<5>(site, &setStageThunk);
    g_ready = true;
    LOG_I(Core, "votes: hooks in ({} calls of the function that sets a quest stage, at {:#x})", std::size(kSites),
          REL::ID(kIdSetStage).offset());
}

bool ready() { return g_ready.load(); }
bool inSession() { return g_session.load(); }

void setSession(bool host, PlayerId me, int players) {
    g_host = host;
    g_me = me;
    g_players = players;
    g_session = true;
}

Out take() {
    std::scoped_lock lock(g_mtx);
    Out out = std::move(g_out);
    g_out = {};
    return out;
}

void apply(const PartyVote& v, const std::string& asker) {
    const bool mine = v.player != kNoPlayer && static_cast<int>(v.player) == g_me.load();
    std::vector<std::pair<std::uint32_t, std::uint16_t>> todo;
    std::string note;
    {
        std::scoped_lock lock(g_mtx);
        const auto key = std::make_pair(v.quest, v.stage);
        switch (v.step) {
            case VoteStep::Open: {
                ++g_votes;
                g_vote = {};
                g_vote.open = true;
                g_vote.id = v.id;
                g_vote.quest = v.quest;
                g_vote.stage = v.stage;
                g_vote.asker = mine ? "You" : asker;
                g_vote.yes = v.yes;
                g_vote.no = v.no;
                g_vote.mine = mine ? 1 : -1;
                g_vote.until = clock::now() + std::chrono::seconds(v.seconds);
                if (const auto it = g_held.find(key); it != g_held.end()) {
                    it->second.state = HeldState::Voting;
                    g_vote.text = it->second.text;
                }
                if (g_vote.text.empty()) {
                    // Not ours: the text comes from our own copy of the quest (game thread).
                    main_thread::post([v] {
                        auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(v.quest);
                        auto text = textFor(editorIdLower(q), v.stage, q);
                        std::scoped_lock inner(g_mtx);
                        if (g_vote.open && g_vote.id == v.id) g_vote.text = std::move(text);
                    });
                }
                g_result.clear();
                note = std::format("Party vote: {} to decide. {} yes, {} no.", mine ? "the others have" : "you have",
                                   keyName(g_keyYes), keyName(g_keyNo));
                LOG_I(Sync, "votes: vote {} opened by {} on quest {:08X} stage {}, {} s", v.id,
                      mine ? "us" : asker, v.quest, v.stage, v.seconds);
                break;
            }
            case VoteStep::Cast:
                if (g_vote.open && g_vote.id == v.id) {
                    g_vote.yes = v.yes;
                    g_vote.no = v.no;
                    if (mine) g_vote.mine = v.value ? 1 : 0;
                }
                break;
            case VoteStep::Closed: {
                const bool yes = v.value != 0;
                if (v.id) (yes ? g_yesCount : g_noCount)++;
                std::string text;
                if (g_vote.open && g_vote.id == v.id) {
                    text = g_vote.text;
                    g_vote = {};
                }
                // The group this stage belongs to, by our own list (the quest's name comes
                // from what we hold, or is looked up on the game thread below).
                std::string group;
                if (const auto it = g_held.find(key); it != g_held.end()) group = it->second.group;
                if (yes) {
                    if (!group.empty()) g_yes.insert(group);
                    for (auto it = g_held.begin(); it != g_held.end();) {
                        if (it->first == key || (!group.empty() && it->second.group == group)) {
                            todo.push_back(it->first);
                            it = g_held.erase(it);
                        } else {
                            ++it;
                        }
                    }
                } else if (const auto it = g_held.find(key); it != g_held.end()) {
                    it->second.state = HeldState::No;
                    it->second.retryAt = clock::now() + std::chrono::seconds(g_retrySeconds);
                }
                if (v.id) {
                    note = std::format("The party voted {} ({} to {}{}).", yes ? "yes" : "no", yes ? v.yes : v.no,
                                       yes ? v.no : v.yes, v.tie ? ", the host broke the tie" : "");
                    showResult(note + (text.empty() ? "" : " " + text));
                }
                LOG_I(Sync, "votes: vote {} on quest {:08X} stage {} closed: {} ({} yes, {} no{}); {} held stage(s) of "
                            "ours go through",
                      v.id, v.quest, v.stage, yes ? "yes" : "no", v.yes, v.no, v.tie ? ", tie broken by the host" : "",
                      todo.size());
                break;
            }
            default: break;
        }
    }
    if (!note.empty()) hud(note);
    if (v.step == VoteStep::Closed && v.value != 0) {
        // On the game thread: games that held nothing learn the group from their own quest,
        // then the held stages are set (never under the lock: setting one runs the hook).
        main_thread::postKeep([v, todo] {
            if (auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(v.quest)) {
                const auto quest = editorIdLower(q);
                std::scoped_lock lock(g_mtx);
                if (const Entry* e = entryFor(quest, v.stage)) g_yes.insert(e->group);
            }
            carryOut(todo, "the party said yes");
        });
    }
}

void allow(std::uint32_t quest, std::uint16_t stage) {
    auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(quest);
    if (!q) return;
    const auto name = editorIdLower(q);
    std::scoped_lock lock(g_mtx);
    if (const Entry* e = entryFor(name, stage)) {
        if (g_yes.insert(e->group).second)
            LOG_I(Sync, "votes: {} stage {} comes from the party's record; choices of group '{}' are settled", name,
                  stage, e->group);
        g_held.erase({quest, stage});
    }
}

void onFrame() {
    if (!g_ready.load()) return;
    int keyYes = 0, keyNo = 0;
    std::uint32_t id = 0;
    {
        std::scoped_lock lock(g_mtx);
        if (g_vote.open && clock::now() > g_vote.until + std::chrono::seconds(15)) {
            // The host's "closed" never came (it left, or the link dropped).
            LOG_W(Sync, "votes: vote {} was never closed by the host; forgotten", g_vote.id);
            for (auto& [key, h] : g_held)
                if (h.state == HeldState::Voting) {
                    h.state = HeldState::No;
                    h.retryAt = clock::now();
                }
            g_vote = {};
        }
        if (g_vote.open) {
            id = g_vote.id;
            keyYes = g_keyYes;
            keyNo = g_keyNo;
        }
    }
    if (!id) {
        g_keyYesWas = g_keyNoWas = false;
        return;
    }
    // The keys count in the game's own menus too (a vote can open while someone is in the
    // Pip-Boy or mid-talk); not while the Co-op window has the keyboard.
    const bool typing = overlay::isOpen();
    const bool yes = !typing && overlay::keyHeld(keyYes);
    const bool no = !typing && overlay::keyHeld(keyNo);
    if (yes && !g_keyYesWas) answer(true);
    else if (no && !g_keyNoWas) answer(false);
    g_keyYesWas = yes;
    g_keyNoWas = no;
}

void answer(bool yes) {
    std::scoped_lock lock(g_mtx);
    if (!g_vote.open) return;
    g_vote.mine = yes ? 1 : 0;
    g_out.casts.push_back({g_vote.id, yes});
    LOG_I(Sync, "votes: we say {} in vote {}", yes ? "yes" : "no", g_vote.id);
}

void askAgain(std::uint32_t quest, std::uint16_t stage) {
    if (g_session.load() && g_players.load() >= 2) {
        std::scoped_lock lock(g_mtx);
        const auto it = g_held.find({quest, stage});
        if (it == g_held.end() || it->second.state == HeldState::Voting) return;
        it->second.state = HeldState::Asking;
        g_out.asks.push_back({quest, stage});
        LOG_I(Sync, "votes: {} stage {}: the vote is called again from the Co-op window", it->second.name, stage);
        return;
    }
    // Nobody to ask: the choice is the player's own again.
    {
        std::scoped_lock lock(g_mtx);
        if (!g_held.erase({quest, stage})) return;
    }
    main_thread::post([quest, stage] { carryOut({{quest, stage}}, "no session, carried out from the Co-op window"); });
}

void afterLoad() {
    std::scoped_lock lock(g_mtx);
    if (!g_held.empty())
        LOG_I(Sync, "votes: a save was loaded; {} held choice(s) forgotten (the save says how the quests stand)",
              g_held.size());
    g_held.clear();
}

void clear() {
    g_session = false;
    g_players = 0;
    std::scoped_lock lock(g_mtx);
    g_vote = {};
    g_out = {};
    g_yes.clear();
    g_result.clear();
    for (auto& [key, h] : g_held) {
        h.state = HeldState::No;
        h.retryAt = clock::now();
        LOG_I(Sync, "votes: the session ended with {} stage {} held; it can be carried out from the Co-op window",
              h.name, key.second);
    }
}

Panel panel() {
    Panel p;
    std::scoped_lock lock(g_mtx);
    const auto now = clock::now();
    if (g_vote.open) {
        p.open = true;
        p.id = g_vote.id;
        p.asker = g_vote.asker;
        p.text = g_vote.text;
        p.yes = g_vote.yes;
        p.no = g_vote.no;
        p.mine = g_vote.mine;
        p.secondsLeft = static_cast<int>(std::max<long long>(
            0, std::chrono::duration_cast<std::chrono::seconds>(g_vote.until - now).count()));
        p.host = g_host.load();
        p.keyYes = keyName(g_keyYes);
        p.keyNo = keyName(g_keyNo);
    } else if (!g_result.empty() && now < g_resultUntil) {
        p.result = g_result;
    }
    return p;
}

std::vector<Held> held() {
    std::vector<Held> out;
    std::scoped_lock lock(g_mtx);
    const bool session = g_session.load() && g_players.load() >= 2;
    for (const auto& [key, h] : g_held) {
        Held x;
        x.quest = key.first;
        x.stage = key.second;
        x.text = h.text;
        x.state = h.state == HeldState::Asking   ? "waiting for the host"
                  : h.state == HeldState::Voting ? "vote running"
                  : session                      ? "the party said no"
                                                 : "held back in the last session";
        x.canAsk = h.state == HeldState::No || (h.state == HeldState::Asking && !session);
        out.push_back(std::move(x));
    }
    return out;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return {std::format("votes: hooks {}, {} on the list, held {} (now {}), let through {}, votes {} ({} yes, {} no)",
                        g_ready.load() ? "in" : "out", g_entries.size(), g_heldCount, g_held.size(), g_passed, g_votes,
                        g_yesCount, g_noCount)};
}

}  // namespace wp::plugin::votes
