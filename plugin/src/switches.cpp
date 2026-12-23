#include "switches.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "npcs.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::switches {
namespace {

using clock = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;

constexpr float kUnitsPerMeter = 70.f;
constexpr float kRangeMeters = 80.0f;       // how far around our character things are read
constexpr float kMineGoneMeters = 95.0f;    // a mine we knew that is gone counts only this near (else its cell left)
constexpr auto  kDisarmWindow = ms(3000);   // a mine gone this soon after our character used it was picked up
constexpr auto  kTerminalWindow = ms(5000); // a turret dying this soon after we sat at a terminal: self-destruct
constexpr auto  kScriptWait = ms(3000);     // how long a script call gets to show before we call it failed
constexpr int   kChattyTells = 8;           // one thing told more often than this in kChattyWindow is left alone
constexpr auto  kChattyWindow = std::chrono::seconds(20);

std::atomic<bool> g_uses{true}, g_mines{true}, g_fixtures{true}, g_actors{true};
std::atomic<bool> g_active{false}, g_installed{false}, g_host{false}, g_listening{false};

std::mutex                 g_mtx;   // g_out, g_used
std::vector<WorldSwitch>   g_out;
std::vector<std::uint32_t> g_used;  // what our own character used, as the game told us (any thread)

// ---- game thread only ----
struct Mine {
    std::uint32_t base = 0;
    RE::NiPoint3  pos;
};
struct ActorSeen {
    bool         off = false;
    std::uint8_t aggression = 0;
    bool         dead = false;
};
// A change another game asked for that goes through a script call: until it shows (or
// kScriptWait is over) what we read is not our own news.
struct Pending {
    bool              want = false;
    clock::time_point until{};
};
using Key = std::pair<std::uint32_t, std::uint8_t>;  // reference (the host's id) and switchSlot

std::unordered_map<std::uint32_t, Mine>              g_minesSeen;
std::unordered_set<std::uint32_t>                    g_minesGone;
std::unordered_map<std::uint32_t, clock::time_point> g_usedAt;      // mines our character used, when
std::unordered_map<std::uint32_t, clock::time_point> g_removing;    // mines we switched off for others, when
std::unordered_map<std::uint32_t, bool>              g_fixtureOn;
std::unordered_map<std::uint32_t, Pending>           g_fixturePending;
std::unordered_map<std::uint32_t, ActorSeen>         g_actorsSeen;  // by our own id
std::unordered_map<std::uint32_t, Pending>           g_actorPending;
std::map<Key, WorldSwitch>                           g_waiting;     // others' word about what isn't loaded here yet
// The explosion of another player's mine, set off a moment after our own mine was switched
// off: ours must be out of the world first, or the blast sets it off for a second one.
struct Blast {
    std::uint32_t     mine = 0, explosion = 0;
    RE::NiPoint3      pos;
    clock::time_point at{};
};
std::vector<Blast> g_blasts;
constexpr auto     kBlastDelay = ms(200);
struct Chatter {
    int               count = 0;
    clock::time_point since{};
    bool              muted = false;
};
std::map<Key, Chatter> g_chatter;

clock::time_point g_lookAt{}, g_waitAt{}, g_summaryAt{}, g_terminalAt{};
bool              g_slowLook = false;
std::uint64_t     g_told = 0, g_heard = 0, g_done = 0, g_same = 0, g_late = 0, g_failed = 0, g_dropped = 0;
std::uint64_t     g_toldUses = 0, g_toldMines = 0, g_toldFixtures = 0, g_toldActors = 0;
std::size_t       g_minesNow = 0, g_fixturesNow = 0, g_actorsNow = 0;
int               g_logs = 0;

bool logMore() {
    if (g_logs >= 400) return false;
    ++g_logs;
    return true;
}

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

std::string nameOfForm(RE::TESForm* form) {
    if (!form) return "unknown";
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", form->GetFormID()) : std::format("{:08X} '{}'", form->GetFormID(), name);
}
std::string nameOfRef(RE::TESObjectREFR* ref) { return nameOfForm(ref ? ref->GetObjectReference() : nullptr); }

std::string whoOf(PlayerId p) {
    return p == kNoPlayer ? std::string("earlier in the session someone") : std::format("player {}", static_cast<int>(p));
}

const char* kindName(SwitchKind k) {
    switch (k) {
        case SwitchKind::Used: return "used";
        case SwitchKind::MineDisarmed: return "mine picked up";
        case SwitchKind::MineExploded: return "mine went off";
        case SwitchKind::Enabled: return "switched on/off";
        case SwitchKind::ActorOff: return "turret/robot off/on";
        case SwitchKind::ActorAggression: return "targeting";
        case SwitchKind::ActorKilled: return "self-destruct";
    }
    return "?";
}

RE::TESObjectREFR* refOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    return form ? form->As<RE::TESObjectREFR>() : nullptr;
}

bool isMine(RE::TESObjectREFR* ref) {
    return ref && (ref->Is(RE::ENUM_FORM_ID::kPGRE) || ref->Is(RE::ENUM_FORM_ID::kPMIS));
}

bool isDead(const RE::Actor* a) {
    const auto life = static_cast<unsigned>(a->lifeState);
    return life == 1 || life == 2;
}
bool isOff(const RE::Actor* a) { return static_cast<unsigned>(a->lifeState) == 3; }  // unconscious

RE::ActorValueInfo* aggressionValue() {
    auto* avs = RE::ActorValue::GetSingleton();
    return avs ? avs->aggression : nullptr;
}
std::uint8_t aggressionOf(RE::Actor* a) {
    auto* info = aggressionValue();
    if (!info) return 0;
    return static_cast<std::uint8_t>(std::clamp(std::lround(a->GetActorValue(*info)), 0l, 3l));
}

float metersFromUs(const RE::NiPoint3& p) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return 1e9f;
    const auto h = player->GetPosition();
    return std::sqrt((p.x - h.x) * (p.x - h.x) + (p.y - h.y) * (p.y - h.y) + (p.z - h.z) * (p.z - h.z)) / kUnitsPerMeter;
}

// The stand-in of a player in our game, in the world if it can be had.
RE::Actor* standInOf(PlayerId player) {
    for (const auto& [owner, actor] : Puppets::get().bodies())
        if (owner == player) return actor;
    for (const auto& s : Puppets::get().standIns())
        if (s.owner == player && s.actor) return s.actor;
    return nullptr;
}

// The explosion a mine's record goes off with, 0 = none.
std::uint32_t explosionOf(RE::TESObjectREFR* mine) {
    auto* base = mine ? mine->GetObjectReference() : nullptr;
    auto* record = base ? base->As<RE::BGSProjectile>() : nullptr;
    return record && record->data.explosionType ? record->data.explosionType->GetFormID() : 0u;
}

// Queues our news for the others. Something that flips again and again (two games' scripts
// disagreeing about it) is left alone after a while, so it can't flood the session.
void tell(const WorldSwitch& s) {
    const Key key{s.ref, switchSlot(s.kind)};
    if (key.second) {
        const auto now = clock::now();
        auto& c = g_chatter[key];
        if (c.muted) return;
        if (now - c.since > kChattyWindow) {
            c.since = now;
            c.count = 0;
        }
        if (++c.count > kChattyTells) {
            c.muted = true;
            LOG_W(Sync, "switches: {:08X} ({}) changed {} times in {} s in our game; it is left alone for the rest of the session",
                  s.ref, kindName(s.kind), c.count, static_cast<int>(kChattyWindow.count()));
            return;
        }
        if (g_chatter.size() > 20000) g_chatter.clear();
    }
    {
        std::scoped_lock lock(g_mtx);
        if (g_out.size() >= 4000) {
            ++g_dropped;
            return;
        }
        g_out.push_back(s);
    }
    ++g_told;
}

// ---- our own game: what changed ----------------------------------------------------------

class ActivateSink final : public RE::BSTEventSink<RE::TESActivateEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent& e, RE::BSTEventSource<RE::TESActivateEvent>*) override {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (g_active && player && e.actionRef.get() == player && e.objectActivated) {
            std::scoped_lock lock(g_mtx);
            if (g_used.size() < 64) g_used.push_back(e.objectActivated->GetFormID());
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
ActivateSink g_activateSink;

// What our own character used since the last frame.
void ownUses(clock::time_point now) {
    std::vector<std::uint32_t> used;
    {
        std::scoped_lock lock(g_mtx);
        used.swap(g_used);
    }
    for (const auto id : used) {
        if (id >= 0xFF000000u) continue;  // made while playing: another id (or nothing) in the others' games
        auto* ref = refOf(id);
        if (g_minesSeen.count(id) || isMine(ref)) {
            // Using a mine is picking it up: when it is gone in a moment, that is why.
            g_usedAt[id] = now;
            continue;
        }
        auto* base = ref ? ref->GetObjectReference() : nullptr;
        if (!g_uses || !base || !base->Is(RE::ENUM_FORM_ID::kACTI)) continue;
        tell({kNoPlayer, id, base->GetFormID(), SwitchKind::Used, 0});
        ++g_toldUses;
        if (logMore())
            LOG_I(Sync, "switches: our character used {:08X} ({}); the others' games have our stand-in use theirs", id,
                  nameOfForm(base));
    }
    for (auto it = g_usedAt.begin(); it != g_usedAt.end();)
        it = now - it->second > std::chrono::seconds(30) ? g_usedAt.erase(it) : std::next(it);
}

void lookMines(const std::vector<objects::Watched>& around, clock::time_point now) {
    std::unordered_set<std::uint32_t> seen;
    for (const auto& w : around) {
        if (w.what != objects::kWatchMines) continue;
        auto* ref = w.ref.get();
        const auto id = ref->GetFormID();
        if (g_removing.count(id)) continue;  // being taken away for another player
        seen.insert(id);
        auto* base = ref->GetObjectReference();
        const bool added = g_minesSeen.try_emplace(id, Mine{base ? base->GetFormID() : 0u, ref->GetPosition()}).second;
        if (added && g_minesGone.erase(id) && logMore())
            LOG_D(Sync, "switches: the mine {:08X} ({}) is back in our game", id, nameOfForm(base));
    }
    g_minesNow = seen.size();
    for (auto it = g_minesSeen.begin(); it != g_minesSeen.end();) {
        const auto id = it->first;
        if (seen.count(id)) {
            ++it;
            continue;
        }
        // No longer among the mines around us: gone, or only out of sight (we walked off,
        // its cell left).
        const auto mine = it->second;
        it = g_minesSeen.erase(it);
        const float away = metersFromUs(mine.pos);
        auto* ref = refOf(id);
        const bool gone = !ref || ref->IsDeleted() || ref->IsDisabled();
        if (away > kMineGoneMeters) continue;
        if (!gone) {
            if (logMore())
                LOG_D(Sync, "switches: the mine {:08X} ({}) {:.0f} m from us is no longer listed, but our game still has it "
                            "(3D {}, cell {}); not told",
                      id, nameOfRef(ref), away, ref->Get3D() ? "yes" : "no", ref->parentCell ? "yes" : "no");
            continue;
        }
        const auto used = g_usedAt.find(id);
        const bool pickedUp = used != g_usedAt.end() && now - used->second <= kDisarmWindow;
        g_minesGone.insert(id);
        tell({kNoPlayer, id, mine.base, pickedUp ? SwitchKind::MineDisarmed : SwitchKind::MineExploded, 0});
        ++g_toldMines;
        if (logMore())
            LOG_I(Sync, "switches: the mine {:08X} ({}) {:.0f} m from us {}; the others are told", id,
                  nameOfForm(RE::TESForm::GetFormByID(mine.base)), away,
                  pickedUp ? "was picked up by our character" : "went off in our game");
    }
    // A mine we switched off for another player that is still there: once more, by the console.
    for (auto it = g_removing.begin(); it != g_removing.end();) {
        if (now - it->second < kScriptWait) {
            ++it;
            continue;
        }
        auto* ref = refOf(it->first);
        if (ref && !ref->IsDeleted() && !ref->IsDisabled()) {
            ++g_failed;
            LOG_W(Sync, "switches: the mine {:08X} is still in our game {} ms after it was switched off for another player; "
                        "trying the console's disable",
                  it->first, static_cast<int>(kScriptWait.count()));
            intro_skip::runConsole(std::format("{}.disable", consoleId(it->first)));
        }
        it = g_removing.erase(it);
    }
}

void lookFixtures(const std::vector<objects::Watched>& around, clock::time_point now) {
    std::size_t count = 0;
    for (const auto& w : around) {
        if (w.what != objects::kWatchFixtures) continue;
        ++count;
        auto* ref = w.ref.get();
        const auto id = ref->GetFormID();
        const bool on = !w.disabled;
        if (const auto p = g_fixturePending.find(id); p != g_fixturePending.end()) {
            if (on != p->second.want && now < p->second.until) continue;  // the script call hasn't run yet
            if (on != p->second.want) {
                ++g_failed;
                LOG_W(Sync, "switches: {:08X} ({}) is still {} here {} ms after another player's game switched it {}", id,
                      nameOfRef(ref), on ? "on" : "off", static_cast<int>(kScriptWait.count()), on ? "off" : "on");
            }
            g_fixturePending.erase(p);
            g_fixtureOn[id] = on;
            continue;
        }
        const auto [it, added] = g_fixtureOn.try_emplace(id, on);
        if (added || it->second == on) continue;  // first look: as the game (or our save) has it; no news
        it->second = on;
        auto* base = ref->GetObjectReference();
        tell({kNoPlayer, id, base ? base->GetFormID() : 0u, SwitchKind::Enabled, static_cast<std::uint8_t>(on ? 1 : 0)});
        ++g_toldFixtures;
        if (logMore())
            LOG_I(Sync, "switches: {:08X} ({}) was switched {} in our game; the others are told", id, nameOfForm(base),
                  on ? "on" : "off");
    }
    g_fixturesNow = count;
    if (g_fixtureOn.size() > 120000) g_fixtureOn.clear();
}

void lookActors(const std::vector<objects::Watched>& around, clock::time_point now) {
    std::size_t count = 0;
    const bool atTerminal = now - g_terminalAt <= kTerminalWindow;
    for (const auto& w : around) {
        if (w.what != objects::kWatchActors) continue;
        auto* actor = w.ref->As<RE::Actor>();
        if (!actor) continue;
        ++count;
        const auto ours = actor->GetFormID();
        ActorSeen is{isOff(actor), aggressionOf(actor), isDead(actor)};
        const auto [it, added] = g_actorsSeen.try_emplace(ours, is);
        if (added) continue;  // first look: no news
        auto& was = it->second;
        // The id the others know it by; one only our own game has is nobody else's business.
        const auto id = npcs::hostIdOf(ours, g_host);
        if (const auto p = g_actorPending.find(ours); p != g_actorPending.end()) {
            if (is.off != p->second.want && now < p->second.until) {
                is.off = was.off;  // the script call hasn't run yet
            } else {
                if (is.off != p->second.want) {
                    ++g_failed;
                    LOG_W(Sync, "switches: {:08X} ({}) is still {} here {} ms after another player's game switched it {}", ours,
                          nameOfRef(actor), is.off ? "off" : "on", static_cast<int>(kScriptWait.count()), is.off ? "on" : "off");
                }
                g_actorPending.erase(p);
                was.off = is.off;
            }
        }
        if (id && !is.dead && !was.dead) {
            if (is.off != was.off) {
                tell({kNoPlayer, id, 0, SwitchKind::ActorOff, static_cast<std::uint8_t>(is.off ? 1 : 0)});
                ++g_toldActors;
                if (logMore())
                    LOG_I(Sync, "switches: {:08X} ({}) was switched {} in our game; the others are told", ours, nameOfRef(actor),
                          is.off ? "off" : "on again");
            }
            if (is.aggression != was.aggression) {
                tell({kNoPlayer, id, 0, SwitchKind::ActorAggression, is.aggression});
                ++g_toldActors;
                if (logMore())
                    LOG_I(Sync, "switches: {:08X} ({}) now treats others at level {} (was {}; 3 = attacks everyone) in our game; "
                                "the others are told",
                          ours, nameOfRef(actor), is.aggression, was.aggression);
            }
        }
        if (id && is.dead && !was.dead && atTerminal) {
            tell({kNoPlayer, id, 0, SwitchKind::ActorKilled, 0});
            ++g_toldActors;
            if (logMore())
                LOG_I(Sync, "switches: {:08X} ({}) died while our character was at a terminal (self-destruct); the others are told",
                      ours, nameOfRef(actor));
        }
        was = is;
    }
    g_actorsNow = count;
    if (g_actorsSeen.size() > 20000) g_actorsSeen.clear();
}

void look(clock::time_point now) {
    // Mines four times a second (one that goes off should go off everywhere at once);
    // fixtures and actors every other time.
    g_slowLook = !g_slowLook;
    unsigned what = g_mines ? objects::kWatchMines : 0u;
    if (g_slowLook) {
        if (g_fixtures) what |= objects::kWatchFixtures;
        if (g_actors) what |= objects::kWatchActors;
        auto* ui = RE::UI::GetSingleton();
        if (ui && ui->GetMenuOpen("TerminalMenu")) g_terminalAt = now;
    }
    if (!what) return;
    const auto around = objects::nearbyWatched(kRangeMeters, what);
    if (what & objects::kWatchMines) lookMines(around, now);
    if (what & objects::kWatchFixtures) lookFixtures(around, now);
    if (what & objects::kWatchActors) lookActors(around, now);
}

// The same explosion at the same spot, made by the engine (see throwables.cpp: the script
// engine's PlaceAtMe makes nothing for an explosion). It is a real one: who stands next to
// it in our game is hurt by it, as in the game it went off in.
void blasts(clock::time_point now) {
    for (auto it = g_blasts.begin(); it != g_blasts.end();) {
        if (now < it->at) {
            ++it;
            continue;
        }
        const auto made = placeObjectAt(it->explosion, it->pos, RE::NiPoint3());
        if (!made) ++g_failed;
        if (logMore()) {
            if (made)
                LOG_I(Sync, "switches: the explosion {:08X} of the mine {:08X} was made here as {:08X}", it->explosion, it->mine,
                      made);
            else
                LOG_W(Sync, "switches: the explosion {:08X} of the mine {:08X} could NOT be made here", it->explosion, it->mine);
        }
        it = g_blasts.erase(it);
    }
}

// ---- another game's word ------------------------------------------------------------------

enum class Did { Done, Same, NotLoaded, Dropped };

Did doUse(const WorldSwitch& s, bool fresh) {
    if (!g_uses || !fresh) return Did::Dropped;  // a use is of its moment
    auto* ref = refOf(s.ref);
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (!ref || ref->IsDeleted() || !base) {
        if (logMore())
            LOG_D(Sync, "switches: {} used {:08X}, which our game doesn't have loaded; nothing done", whoOf(s.player), s.ref);
        return Did::Dropped;
    }
    if (s.base && base->GetFormID() != s.base) {
        LOG_W(Sync, "switches: {} used {:08X}, but ours is {} and theirs {:08X}: another save or load order; nothing done",
              whoOf(s.player), s.ref, nameOfForm(base), s.base);
        return Did::Dropped;
    }
    auto* by = standInOf(s.player);
    if (!by) {
        LOG_W(Sync, "switches: {} used {:08X} ({}), but that player has no stand-in in our game; nothing done", whoOf(s.player),
              s.ref, nameOfForm(base));
        return Did::Dropped;
    }
    const bool sent = scriptUseBy(ref, by);
    if (logMore())
        LOG_I(Sync, "switches: {} used {:08X} ({}); their stand-in {:08X} uses ours ({})", whoOf(s.player), s.ref,
              nameOfForm(base), by->GetFormID(), sent ? "script call sent" : "script call REFUSED");
    return sent ? Did::Done : Did::Dropped;
}

Did doMine(const WorldSwitch& s, bool fresh) {
    if (!g_mines) return Did::Dropped;
    if (g_minesGone.count(s.ref)) return Did::Same;
    auto* ref = refOf(s.ref);
    if (!ref) return Did::NotLoaded;
    if (ref->IsDeleted() || ref->IsDisabled()) {
        g_minesGone.insert(s.ref);
        g_minesSeen.erase(s.ref);
        return Did::Same;
    }
    if (!isMine(ref)) {
        LOG_W(Sync, "switches: {} says the mine {:08X} is gone, but ours is {} and no mine; left alone", whoOf(s.player), s.ref,
              nameOfRef(ref));
        return Did::Dropped;
    }
    auto* base = ref->GetObjectReference();
    if (s.base && base && base->GetFormID() != s.base) {
        LOG_W(Sync, "switches: {} says the mine {:08X} is gone, but ours is {} and theirs {:08X}; left alone", whoOf(s.player),
              s.ref, nameOfForm(base), s.base);
        return Did::Dropped;
    }
    if (!ref->parentCell || !ref->Get3D()) return Did::NotLoaded;
    // Ours is out of the count first, so its going is not told back as our own news.
    g_minesSeen.erase(s.ref);
    g_minesGone.insert(s.ref);
    g_removing[s.ref] = clock::now();
    const bool sent = scriptEnable(ref, false);
    std::string how = "taken away quietly";
    if (s.kind == SwitchKind::MineExploded && fresh) {
        if (const auto explosion = explosionOf(ref)) {
            g_blasts.push_back({s.ref, explosion, ref->GetPosition(), clock::now() + kBlastDelay});
            how = std::format("taken away and its explosion {:08X} set off in its place", explosion);
        } else {
            how = "taken away; its record names no explosion";
        }
    }
    if (logMore())
        LOG_I(Sync, "switches: {} {} the mine {:08X} ({}); ours is {} ({})", whoOf(s.player),
              s.kind == SwitchKind::MineDisarmed ? "picked up" : "set off", s.ref, nameOfForm(base), how,
              sent ? "switch-off sent" : "switch-off REFUSED");
    return Did::Done;
}

Did doFixture(const WorldSwitch& s) {
    if (!g_fixtures) return Did::Dropped;
    if (s.ref >= 0xFF000000u) return Did::Dropped;
    auto* ref = refOf(s.ref);
    if (!ref) return Did::NotLoaded;
    if (ref->IsDeleted() || ref->As<RE::Actor>()) return Did::Dropped;
    auto* base = ref->GetObjectReference();
    if (s.base && base && base->GetFormID() != s.base) {
        LOG_W(Sync, "switches: {} switched {:08X}, but ours is {} and theirs {:08X}; left alone", whoOf(s.player), s.ref,
              nameOfForm(base), s.base);
        return Did::Dropped;
    }
    const bool on = s.value != 0;
    if (!ref->IsDisabled() == on) {
        g_fixtureOn[s.ref] = on;
        g_fixturePending.erase(s.ref);
        return Did::Same;
    }
    const bool sent = scriptEnable(ref, on);
    // Until the call has run, what we read of it is not our own news.
    g_fixturePending[s.ref] = {on, clock::now() + kScriptWait};
    if (logMore())
        LOG_I(Sync, "switches: {} switched {:08X} ({}) {}; ours too ({})", whoOf(s.player), s.ref, nameOfForm(base),
              on ? "on" : "off", sent ? "script call sent" : "script call REFUSED");
    return Did::Done;
}

Did doActor(const WorldSwitch& s, bool fresh) {
    if (!g_actors) return Did::Dropped;
    const auto ours = npcs::ourIdOf(s.ref, g_host);
    if (!ours) {
        // One the host's game made while playing that we have no copy of (yet). A death
        // from before is the host's to tell (npcs.h).
        return s.kind == SwitchKind::ActorKilled && !fresh ? Did::Dropped : Did::NotLoaded;
    }
    auto* ref = refOf(ours);
    auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
    if (!ref) return Did::NotLoaded;
    if (!actor || actor == RE::PlayerCharacter::GetSingleton() || ref->IsDeleted()) return Did::Dropped;
    if (!actor->parentCell || !actor->Get3D() || actor->IsDisabled()) return Did::NotLoaded;
    auto& seen = g_actorsSeen.try_emplace(ours, ActorSeen{isOff(actor), aggressionOf(actor), isDead(actor)}).first->second;
    switch (s.kind) {
        case SwitchKind::ActorOff: {
            const bool off = s.value != 0;
            if (isDead(actor)) return Did::Same;
            if (isOff(actor) == off) {
                seen.off = off;
                g_actorPending.erase(ours);
                return Did::Same;
            }
            const bool sent = scriptSetUnconscious(actor, off);
            g_actorPending[ours] = {off, clock::now() + kScriptWait};
            if (logMore())
                LOG_I(Sync, "switches: {} switched {:08X} ({}) {}; ours too ({})", whoOf(s.player), ours, nameOfRef(actor),
                      off ? "off" : "on again", sent ? "script call sent" : "script call REFUSED");
            return Did::Done;
        }
        case SwitchKind::ActorAggression: {
            auto* info = aggressionValue();
            const auto level = static_cast<std::uint8_t>(std::min<int>(s.value, 3));
            const auto before = aggressionOf(actor);
            seen.aggression = level;
            if (!info || before == level) return Did::Same;
            actor->SetActorValue(*info, static_cast<float>(level));
            const auto after = aggressionOf(actor);
            seen.aggression = after;  // whatever it is now is not our own news
            if (logMore())
                LOG_I(Sync, "switches: {} changed how {:08X} ({}) treats others to level {} (3 = attacks everyone); ours was {}, "
                            "is {} now",
                      whoOf(s.player), ours, nameOfRef(actor), level, before, after);
            if (after != level) ++g_failed;
            return Did::Done;
        }
        case SwitchKind::ActorKilled: {
            if (isDead(actor)) {
                seen.dead = true;
                return Did::Same;
            }
            seen.dead = true;
            const bool sent = scriptKill(actor);
            if (logMore())
                LOG_I(Sync, "switches: {} self-destructed {:08X} ({}) at a terminal; ours is killed too ({})", whoOf(s.player),
                      ours, nameOfRef(actor), sent ? "script call sent" : "script call REFUSED");
            return Did::Done;
        }
        default: return Did::Dropped;
    }
}

Did doNow(const WorldSwitch& s, bool fresh) {
    switch (s.kind) {
        case SwitchKind::Used: return doUse(s, fresh);
        case SwitchKind::MineDisarmed:
        case SwitchKind::MineExploded: return doMine(s, fresh);
        case SwitchKind::Enabled: return doFixture(s);
        case SwitchKind::ActorOff:
        case SwitchKind::ActorAggression:
        case SwitchKind::ActorKilled: return doActor(s, fresh);
    }
    return Did::Dropped;
}

void count(Did d) {
    if (d == Did::Done) ++g_done;
    else if (d == Did::Same) ++g_same;
}

}  // namespace

void configure(const Settings& s) {
    g_uses = s.syncUses;
    g_mines = s.syncMines;
    g_fixtures = s.syncFixtures;
    g_actors = s.syncActorSwitches;
}

void setHost(bool weHost) { g_host = weHost; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_uses && !g_mines && !g_fixtures && !g_actors) {
        LOG_I(Sync, "switches: sync_uses, sync_mines, sync_fixtures and sync_actor_switches are all 0; traps, mines, turrets "
                    "and what terminals switch are each game's own");
        return;
    }
    const auto aid = RE::ID::TESActivateEvent::GetEventSource;
    if (crash_log::knowsId(aid.id()) && rtti::inGameImage(aid.address())) {
        if (auto* source = RE::TESActivateEvent::GetEventSource()) {
            source->RegisterSink(&g_activateSink);
            g_listening = true;
        }
    }
    LOG_I(Sync, "switches: watching within {:.0f} m of our character: switches and trap pieces it uses (sync_uses {}{}), mines "
                "of the world (sync_mines {}), what terminals and scripts switch on or off (sync_fixtures {}), turrets and "
                "robots switched off, turned or self-destructed (sync_actor_switches {})",
          kRangeMeters, g_uses.load() ? 1 : 0,
          g_listening ? "" : " but NOT available: the game gave no activate event; a picked-up mine will count as gone off",
          g_mines.load() ? 1 : 0, g_fixtures.load() ? 1 : 0, g_actors.load() ? 1 : 0);
}

std::vector<WorldSwitch> take() {
    g_active = true;
    std::vector<WorldSwitch> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const WorldSwitch& s) {
    if (!validWorldSwitch(s)) return;
    ++g_heard;
    const bool fresh = s.player != kNoPlayer;
    const Key key{s.ref, switchSlot(s.kind)};
    const auto did = doNow(s, fresh);
    count(did);
    if (did != Did::NotLoaded) {
        if (key.second) g_waiting.erase(key);
        return;
    }
    if (key.second && (g_waiting.size() < 8000 || g_waiting.count(key))) g_waiting[key] = s;
}

void onFrame() {
    if (!g_active || (!g_uses && !g_mines && !g_fixtures && !g_actors)) return;
    const auto now = clock::now();
    // While a loading screen is up the world is being put together: nothing to read yet.
    // What stands behind it may be another place or another save: we start looking afresh
    // (the host tells a guest how things stand once the loading screen is over).
    if (load_watch::loading()) {
        g_minesSeen.clear();
        g_fixtureOn.clear();
        g_fixturePending.clear();
        g_actorsSeen.clear();
        g_actorPending.clear();
        g_removing.clear();
        g_blasts.clear();
        std::scoped_lock lock(g_mtx);
        g_used.clear();
        return;
    }
    // Others' word first, so what loads here already switched by them is never taken for our own news.
    if (!g_waiting.empty() && now - g_waitAt >= ms(500)) {
        g_waitAt = now;
        int tried = 0;
        for (auto it = g_waiting.begin(); it != g_waiting.end() && tried < 300; ++tried) {
            const auto did = doNow(it->second, false);
            if (did == Did::NotLoaded) {
                ++it;
                continue;
            }
            count(did);
            ++g_late;
            it = g_waiting.erase(it);
        }
    }
    blasts(now);
    ownUses(now);
    if (now - g_lookAt >= ms(250)) {
        g_lookAt = now;
        look(now);
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        LOG_I(Sync, "switches: around us {} mines, {} fixtures, {} actors; so far told {} ({} uses, {} mines, {} switched on/off, "
                    "{} turret/robot changes; {} dropped), heard {} ({} done here, {} already so, {} done on loading, {} failed), "
                    "{} waiting to load",
              g_minesNow, g_fixturesNow, g_actorsNow, g_told, g_toldUses, g_toldMines, g_toldFixtures, g_toldActors, g_dropped,
              g_heard, g_done, g_same, g_late, g_failed, g_waiting.size());
    }
}

void clear() {
    g_active = false;
    g_minesSeen.clear();
    g_minesGone.clear();
    g_usedAt.clear();
    g_removing.clear();
    g_fixtureOn.clear();
    g_fixturePending.clear();
    g_actorsSeen.clear();
    g_actorPending.clear();
    g_waiting.clear();
    g_blasts.clear();
    g_chatter.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_used.clear();
}

}  // namespace wp::plugin::switches
