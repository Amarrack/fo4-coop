#include "settlements.h"
#include "session_role.h"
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
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "crash_log.h"
#include "doors.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "npcs.h"
#include "objects.h"
#include "puppets.h"
#include "rtti_peek.h"
#include "workshop.h"

namespace wp::plugin::settlements {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr std::uint32_t kMade = 0xFF000000u;  // ids from here up were made while playing
constexpr float         kWireRangeMeters = 120.f;
constexpr int           kLogBudget = 500;

std::atomic<bool> g_on{true}, g_ratings{true}, g_ownership{true}, g_jobs{true}, g_wiresOn{true}, g_switches{true};
std::atomic<bool> g_turrets{true}, g_hostCounts{true}, g_affinity{true};
std::atomic<bool> g_active{false}, g_installed{false}, g_weHost{false};
std::atomic<int>  g_we{kNoPlayer};

std::mutex                  g_mtx;  // g_out, g_debug, g_valuePatterns, g_affinityPatterns
std::vector<SettlementFact> g_out;
std::vector<std::string>    g_debug;
std::vector<std::string>    g_valuePatterns, g_affinityPatterns;

// Game thread only from here on.
bool g_canOwner = false;
std::vector<RE::ActorValueInfo*> g_benchValues, g_companionValues;
std::uint32_t                    g_ownedValue = 0, g_affinityValue = 0;

// Values: what the host last told per reference; what a guest was told and what its own
// game had before (put back when the session ends).
std::unordered_map<std::uint32_t, std::unordered_map<std::uint32_t, float>> g_toldValues, g_wantValues, g_ownValues;
std::unordered_set<std::uint32_t> g_ownedAsked;  // workbenches whose ownership script we called

// Built things, by our own id.
std::unordered_map<std::uint32_t, int>           g_open;   // 1 open/on, 0 closed/off, as last told or heard
std::unordered_map<std::uint32_t, std::uint32_t> g_owner;  // the actor it belongs to (the host's id), 0 nobody
// We just did another game's word to it: how it stands for the next moments is no news of
// ours. (Should our game not take the word, that is not told either: it must never undo
// what the host's game did.)
std::unordered_map<std::uint32_t, clock::time_point> g_quiet;
struct WireEnds {
    std::uint32_t a = 0, b = 0;
};
std::unordered_map<std::uint32_t, WireEnds> g_wires;  // wires the party knows, by our id
struct Expect {  // a wire we asked the game to string for someone else's
    FactRef           name;
    std::uint32_t     a = 0, b = 0, base = 0;
    clock::time_point askedAt{};
    int               tries = 0;
};
std::vector<Expect> g_expect;
struct Waiting {  // a fact whose references aren't here yet
    SettlementFact    fact;
    clock::time_point since{};
};
std::vector<Waiting> g_waiting;

clock::time_point g_valuesAt{}, g_builtAt{}, g_wiresAt{}, g_waitAt{}, g_summaryAt{}, g_assertAt{};
std::uint64_t g_toldValuesCount = 0, g_toldOpen = 0, g_toldJobs = 0, g_toldWires = 0, g_toldLinks = 0;
std::uint64_t g_gotValues = 0, g_setValues = 0, g_resetValues = 0, g_gotOpen = 0, g_gotJobs = 0, g_gotWires = 0;
std::uint64_t g_wiresStrung = 0, g_wiresFailed = 0, g_jobsDone = 0, g_counted = 0, g_turretsPlaced = 0;
int           g_logs = 0, g_ownerLogs = 0, g_linkLogs = 0;

bool logNow() {
    if (g_logs >= kLogBudget) return false;
    ++g_logs;
    return true;
}

template <class Id>
bool known(const Id& id) {
    return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
}

// "Workshop*" against an editor ID, letter case ignored; * stands for anything.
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

std::string_view editorId(const RE::ActorValueInfo* av) {
    const char* ed = av ? av->formEditorID.c_str() : nullptr;
    return ed ? std::string_view{ed} : std::string_view{};
}

std::string valueName(std::uint32_t av) {
    auto* form = RE::TESForm::GetFormByID(av);
    auto* info = form ? form->As<RE::ActorValueInfo>() : nullptr;
    const auto ed = editorId(info);
    return ed.empty() ? std::format("{:08X}", av) : std::string(ed);
}

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

RE::TESObjectREFR* refOf(std::uint32_t id) {
    auto* form = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? ref : nullptr;
}

bool loaded(RE::TESObjectREFR* ref) { return ref && !ref->IsDisabled() && ref->parentCell && ref->Get3D(); }

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (!base) return "unknown";
    const auto name = RE::TESFullName::GetFullName(*base);
    return name.empty() ? std::format("{:08X}", base->GetFormID()) : std::format("'{}'", name);
}

std::string who(const SettlementFact& f) {
    return f.player == kNoPlayer ? std::string("earlier someone")
                                 : f.player == sessionHost() ? std::string("the host") : std::format("player {}", static_cast<int>(f.player));
}

void queue(const SettlementFact& f) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 8000) g_out.push_back(f);
}

void publish() {
    auto line = std::format("settlements: told {} values, {} switches, {} jobs, {} wires, {} turrets; heard {} values ({} set, "
                            "{} set again), {} switches, {} jobs ({} done), {} wires ({} strung, {} failed); {} waiting; "
                            "{} of a guest's objects counted in our settlement",
                            g_toldValuesCount, g_toldOpen, g_toldJobs, g_toldWires, g_toldLinks, g_gotValues, g_setValues,
                            g_resetValues, g_gotOpen, g_gotJobs, g_jobsDone, g_gotWires, g_wiresStrung, g_wiresFailed,
                            g_waiting.size() + g_expect.size(), g_counted);
    std::scoped_lock lock(g_mtx);
    g_debug = {std::move(line)};
}

// ---- Values: a workbench's ratings and ownership, a companion's affinity ----

void tellValues(std::uint32_t id, RE::TESObjectREFR* ref, const std::vector<RE::ActorValueInfo*>& values, const char* what) {
    auto& told = g_toldValues[id];
    const bool first = told.empty();
    int news = 0;
    for (auto* av : values) {
        const float v = ref->GetActorValue(*av);
        if (!std::isfinite(v)) continue;
        const auto [it, added] = told.try_emplace(av->GetFormID(), v);
        if (!added && std::fabs(it->second - v) < 0.005f) continue;
        it->second = v;
        SettlementFact f;
        f.kind = FactKind::Value;
        f.subject = {kNoPlayer, id};
        f.a = av->GetFormID();
        f.value = v;
        queue(f);
        ++g_toldValuesCount;
        ++news;
        if (!first && logNow())
            LOG_I(Sync, "settlements: our {} {:08X} ({}): {} is {:.2f} now; the guests are told", what, id, nameOfRef(ref),
                  editorId(av), v);
    }
    if (first && news)
        LOG_I(Sync, "settlements: our {} {:08X} ({}): its {} values are told to the guests, who set theirs the same", what, id,
              nameOfRef(ref), news);
}

// Host: the workbench of every settlement a player stands in, and our companions.
void lookValues() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    if (g_ratings && !g_benchValues.empty()) {
        std::vector<std::uint32_t> benches;
        const auto add = [&](std::uint32_t b) {
            if (b && b < kMade && std::find(benches.begin(), benches.end(), b) == benches.end()) benches.push_back(b);
        };
        add(workshop::benchAt(player));
        for (const auto& s : Puppets::get().standIns()) add(workshop::benchAt(s.actor));
        for (const auto b : benches)
            if (auto* ref = refOf(b)) tellValues(b, ref, g_benchValues, "workbench");
    }
    if (g_affinity && !g_companionValues.empty()) {
        for (const auto id : npcs::hostCompanions()) {
            if (id >= kMade) continue;  // made while playing: another id in every game
            if (auto* ref = refOf(id)) tellValues(id, ref, g_companionValues, "companion");
        }
    }
}

// Guest: one of our own references gets the host's value.
void setValue(std::uint32_t id, RE::TESObjectREFR* ref, RE::ActorValueInfo* av, float want, bool again) {
    const float have = ref->GetActorValue(*av);
    if (std::fabs(have - want) < 0.005f) return;
    const auto avId = av->GetFormID();
    g_ownValues[id].try_emplace(avId, have);  // what our own game had, for when the session ends
    if (avId == g_ownedValue && want > 0.f && have <= 0.f && g_ownership && g_ownedAsked.insert(id).second) {
        // The game's own way of handing a settlement to the player: its workbench can be used here too.
        const auto cmd = std::format("{}.cf \"WorkshopScript.SetOwnedByPlayer\" true", consoleId(id));
        intro_skip::runConsole(cmd);
        LOG_I(Sync, "settlements: the host owns the settlement of workbench {:08X} ({}); our game is told we own it too ({})",
              id, nameOfRef(ref), cmd);
    }
    ref->SetActorValue(*av, want);
    ++(again ? g_resetValues : g_setValues);
    if (avId == g_affinityValue && !again && g_wantValues[id].count(avId) && std::fabs(want - have) >= 1.f) {
        const auto text = std::format("{} {} that.", nameOfRef(ref), want > have ? "liked" : "disliked");
        RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
    }
    if (logNow())
        LOG_I(Sync, "settlements: {:08X} ({}): {} was {:.2f} in our game, the host's is {:.2f}; set{} (now {:.2f})", id,
              nameOfRef(ref), editorId(av), have, want, again ? " again (our own game had changed it)" : "",
              ref->GetActorValue(*av));
}

bool applyValue(const SettlementFact& f) {
    if (f.subject.maker != kNoPlayer || f.subject.ref >= kMade) return true;
    auto* form = RE::TESForm::GetFormByID(f.a);
    auto* av = form ? form->As<RE::ActorValueInfo>() : nullptr;
    auto* ref = refOf(f.subject.ref);
    if (!av || !ref) return true;  // not in our game: nothing to set
    const bool actor = ref->As<RE::Actor>() != nullptr;
    if (actor ? !g_affinity : !g_ratings) return true;
    // Only values this module shares: nothing else is set on another game's word.
    const auto& mine = actor ? g_companionValues : g_benchValues;
    if (std::find(mine.begin(), mine.end(), av) == mine.end()) return true;
    ++g_gotValues;
    setValue(f.subject.ref, ref, av, f.value, false);
    g_wantValues[f.subject.ref][f.a] = f.value;
    return true;
}

// Guest: our own game's scripts recount a settlement now and then; the host's numbers are set again.
void assertValues() {
    for (const auto& [id, values] : g_wantValues) {
        auto* ref = refOf(id);
        if (!ref) continue;
        for (const auto& [avId, want] : values) {
            auto* form = RE::TESForm::GetFormByID(avId);
            if (auto* av = form ? form->As<RE::ActorValueInfo>() : nullptr) setValue(id, ref, av, want, true);
        }
    }
}

// ---- Built things: switches and who they belong to ----

std::uint32_t ownerOf(RE::TESObjectREFR* ref) {
    if (!g_canOwner) return 0;
    auto* owner = ref->GetOwner();
    if (!owner) return 0;
    if (g_ownerLogs < 12) {
        ++g_ownerLogs;
        LOG_D(Sync, "settlements: {:08X} ({}) has owner {:08X} (form type {})", ref->GetFormID(), nameOfRef(ref),
              owner->GetFormID(), static_cast<int>(owner->GetFormType()));
    }
    return owner->Is(RE::ENUM_FORM_ID::kACHR) ? owner->GetFormID() : 0;
}

void lookBuilt(clock::time_point now) {
    const bool host = g_weHost;
    for (auto it = g_quiet.begin(); it != g_quiet.end();) it = now >= it->second ? g_quiet.erase(it) : std::next(it);
    for (const auto& [ours, base] : workshop::sharedBuilt()) {
        if (ours < kMade) continue;
        auto* ref = refOf(ours);
        if (!loaded(ref)) continue;
        PlayerId      maker = kNoPlayer;
        std::uint32_t theirs = 0;
        if (!workshop::partyName(ours, maker, theirs)) continue;
        const bool quiet = g_quiet.count(ours) != 0;
        if (g_switches) {
            const int state = doors::openStateOf(ref);
            if (state >= 0) {
                const auto [it, added] = g_open.try_emplace(ours, state);
                // The host says how everything stands; a guest only what changes in its game.
                if (quiet) {
                    it->second = state;
                } else if (added ? host : it->second != state) {
                    it->second = state;
                    SettlementFact f;
                    f.kind = FactKind::Open;
                    f.subject = {maker, theirs};
                    f.value = state ? 1.f : 0.f;
                    queue(f);
                    ++g_toldOpen;
                    if (!added && logNow())
                        LOG_I(Sync, "settlements: {:08X} ({}) is {} in our game now; the others are told", ours, nameOfRef(ref),
                              state ? "open/on" : "closed/off");
                }
            }
        }
        if (g_jobs && g_canOwner) {
            const auto local = ownerOf(ref);
            const auto actor = local ? npcs::hostIdOf(local, host) : 0;
            if (local && !actor) continue;  // an actor the host's game doesn't know (yet)
            const auto [it, added] = g_owner.try_emplace(ours, actor);
            if (quiet) {
                it->second = actor;
            } else if (added ? (host && actor) : it->second != actor) {
                const auto before = added ? 0u : it->second;
                // A guest's own change is a wish; the host's game does it and says how it stands.
                it->second = actor;
                SettlementFact f;
                f.kind = FactKind::Assign;
                f.subject = {maker, theirs};
                f.x = {kNoPlayer, actor};
                queue(f);
                ++g_toldJobs;
                if (logNow())
                    LOG_I(Sync, "settlements: {:08X} ({}) belongs to {} in our game now (before: {}); {}", ours, nameOfRef(ref),
                          actor ? std::format("settler {:08X}", actor) : std::string("nobody"),
                          before ? std::format("{:08X}", before) : std::string("nobody"),
                          host ? "the guests are told" : "the host's game is asked to do the same");
            }
        }
    }
}

bool applyOpen(const SettlementFact& f) {
    if (!g_switches) return true;
    const auto ours = workshop::oursOf(f.subject.maker, f.subject.ref);
    auto* ref = refOf(ours);
    if (!ours || !loaded(ref)) return false;
    const int want = f.value != 0.f ? 1 : 0;
    const int have = doors::openStateOf(ref);
    g_open[ours] = want;  // what the others know needs no word back
    g_quiet[ours] = clock::now() + seconds(3);
    if (have < 0 || have == want) return true;
    doors::setOpenState(ref, want != 0);
    if (logNow())
        LOG_I(Sync, "settlements: {} turned {:08X} ({}) {}; done here too", who(f), ours, nameOfRef(ref),
              want ? "open/on" : "closed/off");
    return true;
}

bool applyAssign(const SettlementFact& f) {
    if (!g_jobs) return true;
    const auto ours = workshop::oursOf(f.subject.maker, f.subject.ref);
    auto* ref = refOf(ours);
    if (!ours || !ref) return false;
    const bool host = g_weHost;
    const auto actor = f.x.ref ? npcs::ourIdOf(f.x.ref, host) : 0;
    if (f.x.ref && (!actor || !refOf(actor))) return false;  // that settler isn't in our game (yet)
    if (host) {
        // A guest's wish: our game's own settlement script gives the settler the job. What
        // comes of it is read from the object and told to everyone (lookBuilt).
        const auto cmd = actor ? std::format("cqf WorkshopParent \"WorkshopParentScript.AssignActorToObjectPUBLIC\" {:08X} {:08X}",
                                             actor, ours)
                               : std::format("cqf WorkshopParent \"WorkshopParentScript.UnassignObject\" {:08X}", ours);
        intro_skip::runConsole(cmd);
        ++g_jobsDone;
        LOG_I(Sync, "settlements: {} wants {:08X} ({}) to belong to {}; our game's settlement script is asked ({})", who(f), ours,
              nameOfRef(ref), actor ? std::format("settler {:08X}", actor) : std::string("nobody"), cmd);
        return true;
    }
    g_quiet[ours] = clock::now() + seconds(8);
    if (!g_canOwner || ownerOf(ref) == actor) return true;
    const auto cmd = actor ? std::format("{}.cf \"ObjectReference.SetActorRefOwner\" {:08X}", consoleId(ours), actor)
                           : std::format("{}.cf \"ObjectReference.SetActorRefOwner\" none", consoleId(ours));
    intro_skip::runConsole(cmd);
    ++g_jobsDone;
    if (logNow())
        LOG_I(Sync, "settlements: in the host's game {:08X} ({}) belongs to {}; ours is given the same owner ({})", ours,
              nameOfRef(ref), actor ? std::format("settler {:08X} (ours {:08X})", f.x.ref, actor) : std::string("nobody"), cmd);
    return true;
}

// ---- Wires ----

bool endsOf(RE::TESObjectREFR* wire, WireEnds& out) {
    auto* links = wire->extraList ? wire->extraList->GetByType<RE::ExtraPowerLinks>() : nullptr;
    if (!links) return false;
    const auto n = links->powerLinks.size();
    if (g_linkLogs < 12) {
        ++g_linkLogs;
        std::string text;
        for (const auto& l : links->powerLinks) text += std::format(" {:08X}(type {})", l.formID, l.linkType);
        LOG_D(Sync, "settlements: wire {:08X} has {} power links:{}", wire->GetFormID(), n, text);
    }
    if (n != 2) return false;
    out.a = links->powerLinks[0].formID;
    out.b = links->powerLinks[1].formID;
    return out.a && out.b && out.a != out.b;
}

bool sameEnds(const WireEnds& w, std::uint32_t a, std::uint32_t b) { return (w.a == a && w.b == b) || (w.a == b && w.b == a); }

void lookWires(clock::time_point now) {
    for (const auto& r : objects::nearbyMade(kWireRangeMeters)) {
        auto* ref = r.get();
        auto* base = ref->GetObjectReference();
        if (!base || !base->Is(RE::ENUM_FORM_ID::kBNDS)) continue;
        const auto id = ref->GetFormID();
        if (g_wires.count(id)) continue;
        WireEnds ends;
        if (!endsOf(ref, ends)) continue;
        auto* endA = refOf(ends.a);
        const auto bench = endA ? workshop::benchOf(endA) : 0;
        // One we asked the game for, for someone else's wire?
        const auto e = std::find_if(g_expect.begin(), g_expect.end(), [&](const Expect& x) { return sameEnds(ends, x.a, x.b); });
        if (e != g_expect.end()) {
            workshop::adopt(e->name.maker, e->name.ref, id, base->GetFormID(), bench);
            g_wires[id] = ends;
            ++g_wiresStrung;
            if (logNow())
                LOG_I(Sync, "settlements: our wire {:08X} now hangs between {:08X} and {:08X}, like player {}'s {:08X}", id, ends.a,
                      ends.b, static_cast<int>(e->name.maker), e->name.ref);
            g_expect.erase(e);
            continue;
        }
        // A wire of our own game: told once both of its ends are things the party shares.
        PlayerId      am = kNoPlayer, bm = kNoPlayer, wm = kNoPlayer;
        std::uint32_t at = 0, bt = 0, wt = 0;
        if (!workshop::partyName(ends.a, am, at) || !workshop::partyName(ends.b, bm, bt)) continue;
        workshop::announce(ref, bench);
        if (!workshop::partyName(id, wm, wt)) continue;
        g_wires[id] = ends;
        SettlementFact f;
        f.kind = FactKind::Wire;
        f.subject = {wm, wt};
        f.x = {am, at};
        f.y = {bm, bt};
        f.a = base->GetFormID();
        queue(f);
        ++g_toldWires;
        if (logNow())
            LOG_I(Sync, "settlements: a wire of our game ({:08X}) hangs between {:08X} ({}) and {:08X} ({}); the others are told",
                  id, ends.a, nameOfRef(endA), ends.b, nameOfRef(refOf(ends.b)));
    }
    // A wire that is gone from our game is scrapped for everyone.
    for (auto it = g_wires.begin(); it != g_wires.end();) {
        auto* form = RE::TESForm::GetFormByID(it->first);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        auto* base = ref ? ref->GetObjectReference() : nullptr;
        if (ref && !ref->IsDeleted() && !ref->IsDisabled() && base && base->Is(RE::ENUM_FORM_ID::kBNDS)) {
            ++it;
            continue;
        }
        if (workshop::announceGone(it->first) && logNow())
            LOG_I(Sync, "settlements: our wire {:08X} is gone; the others are told", it->first);
        it = g_wires.erase(it);
    }
    // Wires the game did not string for us.
    for (auto it = g_expect.begin(); it != g_expect.end();) {
        if (now - it->askedAt < seconds(8)) {
            ++it;
            continue;
        }
        if (it->tries < 3 && loaded(refOf(it->a)) && loaded(refOf(it->b))) {
            ++it->tries;
            it->askedAt = now;
            intro_skip::runConsole(std::format("{}.cf \"ObjectReference.AttachWire\" {:08X}", consoleId(it->a), it->b));
            ++it;
            continue;
        }
        ++g_wiresFailed;
        LOG_W(Sync, "settlements: the game strung no wire between our {:08X} and {:08X} for player {}'s wire {:08X} in {} "
                    "tries (ObjectReference.AttachWire comes with the script extender's own scripts: are they installed?)",
              it->a, it->b, static_cast<int>(it->name.maker), it->name.ref, it->tries);
        it = g_expect.erase(it);
    }
}

bool applyWire(const SettlementFact& f) {
    if (!g_wiresOn) return true;
    if (workshop::oursOf(f.subject.maker, f.subject.ref)) return true;  // we have it
    if (std::any_of(g_expect.begin(), g_expect.end(), [&](const Expect& x) { return x.name == f.subject; })) return true;
    const auto a = workshop::oursOf(f.x.maker, f.x.ref), b = workshop::oursOf(f.y.maker, f.y.ref);
    auto* refA = refOf(a);
    auto* refB = refOf(b);
    if (!a || !b || !loaded(refA) || !loaded(refB)) return false;
    // Our own save may hold the same wire already (the host's settlement, built before the session).
    for (const auto& [id, ends] : g_wires) {
        if (!sameEnds(ends, a, b)) continue;
        PlayerId      m = kNoPlayer;
        std::uint32_t t = 0;
        if (workshop::partyName(id, m, t)) return true;  // already someone's
    }
    Expect e;
    e.name = f.subject;
    e.a = a;
    e.b = b;
    e.base = f.a;
    e.askedAt = clock::now();
    e.tries = 1;
    g_expect.push_back(e);
    g_wiresAt = {};
    const auto cmd = std::format("{}.cf \"ObjectReference.AttachWire\" {:08X}", consoleId(a), b);
    intro_skip::runConsole(cmd);
    if (logNow())
        LOG_I(Sync, "settlements: {} strung wire {}:{:08X} between {} and {}; our game is asked for one between our {:08X} and "
                    "{:08X} ({})",
              who(f), static_cast<int>(f.subject.maker), f.subject.ref, nameOfRef(refA), nameOfRef(refB), a, b, cmd);
    return true;
}

// ---- Turrets ----

bool applyLink(const SettlementFact& f) {
    if (!g_turrets || g_weHost) return true;
    if (static_cast<int>(f.subject.maker) != g_we.load()) return true;  // someone else's: the host's actor is shown here
    auto* ref = refOf(f.subject.ref);
    if (!ref || !ref->As<RE::Actor>()) return true;  // ours is gone
    const bool news = npcs::pair(f.x.ref, f.subject.ref);
    if (news)
        LOG_I(Sync, "settlements: the {} we built ({:08X}) stands in the host's game as {:08X}; ours shows the host's from now on",
              nameOfRef(ref), f.subject.ref, f.x.ref);
    return true;
}

bool applyNow(const SettlementFact& f) {
    switch (f.kind) {
        case FactKind::Value: return applyValue(f);
        case FactKind::Open: ++g_gotOpen; return applyOpen(f);
        case FactKind::Assign: ++g_gotJobs; return applyAssign(f);
        case FactKind::Wire: ++g_gotWires; return applyWire(f);
        case FactKind::Link: return applyLink(f);
        default: return true;
    }
}

std::vector<RE::ActorValueInfo*> valuesLike(const std::vector<std::string>& patterns) {
    std::vector<RE::ActorValueInfo*> out;
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) return out;
    for (auto* av : data->GetFormArray<RE::ActorValueInfo>()) {
        if (!av) continue;
        const auto ed = editorId(av);
        if (ed.empty()) continue;
        for (const auto& p : patterns)
            if (!p.empty() && glob(p, ed)) {
                if (out.size() < 200) out.push_back(av);
                break;
            }
    }
    return out;
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncSettlements;
    g_ratings = s.settlementRatings;
    g_ownership = s.settlementOwnership;
    g_jobs = s.settlementJobs;
    g_wiresOn = s.settlementWires;
    g_switches = s.settlementSwitches;
    g_turrets = s.settlementTurrets;
    g_hostCounts = s.workshopHostCounts;
    g_affinity = s.companionAffinity;
    std::scoped_lock lock(g_mtx);
    g_valuePatterns = s.settlementValues;
    g_affinityPatterns = s.companionValues;
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "settlements: sync_settlements 0; ratings, jobs, wires, switches and companion affinity are not shared");
        return;
    }
    std::vector<std::string> bench, companion;
    {
        std::scoped_lock lock(g_mtx);
        bench = g_valuePatterns;
        companion = g_affinityPatterns;
    }
    g_benchValues = valuesLike(bench);
    g_companionValues = valuesLike(companion);
    for (auto* av : g_benchValues)
        if (glob("WorkshopPlayerOwnership", editorId(av))) g_ownedValue = av->GetFormID();
    for (auto* av : g_companionValues)
        if (glob("CA_Affinity", editorId(av))) g_affinityValue = av->GetFormID();
    g_canOwner = known(RE::ID::TESObjectREFR::GetOwner);
    std::string names;
    for (auto* av : g_benchValues)
        if (names.size() < 1200) names += std::format(" {}", editorId(av));
    std::string companionNames;
    for (auto* av : g_companionValues)
        if (companionNames.size() < 600) companionNames += std::format(" {}", editorId(av));
    LOG_I(Sync, "settlements: shared with the host's game as the truth (sync_settlements = 1): ratings {} ({} workbench "
                "values:{}), ownership {} (value {}), jobs {} (owner of an object {}), wires {}, switches {}, turrets {}, a "
                "guest's objects counted on the host {}; companion affinity {} ({} values:{})",
          g_ratings.load() ? "on" : "off", g_benchValues.size(), names.empty() ? " NONE FOUND" : names,
          g_ownership.load() ? "on" : "off", g_ownedValue ? "found" : "NOT found", g_jobs.load() ? "on" : "off",
          g_canOwner ? "readable" : "NOT readable", g_wiresOn.load() ? "on" : "off", g_switches.load() ? "on" : "off",
          g_turrets.load() ? "on" : "off", g_hostCounts.load() ? "on" : "off", g_affinity.load() ? "on" : "off",
          g_companionValues.size(), companionNames.empty() ? " NONE FOUND" : companionNames);
    publish();
}

std::vector<SettlementFact> take(PlayerId we, bool host) {
    g_we = we;
    g_weHost = host;
    g_active = true;
    std::vector<SettlementFact> out;
    std::scoped_lock lock(g_mtx);
    if (g_out.size() <= 60) {
        out.swap(g_out);
    } else {
        out.assign(g_out.begin(), g_out.begin() + 60);
        g_out.erase(g_out.begin(), g_out.begin() + 60);
    }
    return out;
}

void apply(const SettlementFact& f) {
    if (!g_on || !g_installed) return;
    if (applyNow(f)) return;
    // What it speaks of isn't in our game yet: tried again as things load. The newest word wins.
    for (auto& w : g_waiting) {
        if (w.fact.kind == f.kind && w.fact.subject == f.subject && (f.kind != FactKind::Value || w.fact.a == f.a)) {
            w.fact = f;
            w.since = clock::now();
            return;
        }
    }
    if (g_waiting.size() < 6000) g_waiting.push_back({f, clock::now()});
}

void onFrame() {
    if (!g_on || !g_installed || !g_active) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell || g_we.load() == kNoPlayer) return;
    const auto now = clock::now();
    // Behind a loading screen may stand another save: what we knew of our own game is read
    // afresh (the host tells a guest how things stand once the loading screen is over).
    if (load_watch::loading()) {
        g_open.clear();
        g_owner.clear();
        g_wires.clear();
        return;
    }
    const bool host = g_weHost;
    if (!g_waiting.empty() && now - g_waitAt >= seconds(1)) {
        g_waitAt = now;
        int tried = 0;
        for (auto it = g_waiting.begin(); it != g_waiting.end() && tried < 300; ++tried) {
            if (applyNow(it->fact) || now - it->since > std::chrono::minutes(20)) it = g_waiting.erase(it);
            else ++it;
        }
    }
    if (host && now - g_valuesAt >= seconds(3)) {
        g_valuesAt = now;
        lookValues();
    }
    if (!host && now - g_assertAt >= seconds(5)) {
        g_assertAt = now;
        assertValues();
    }
    if ((g_switches || g_jobs) && now - g_builtAt >= seconds(1)) {
        g_builtAt = now;
        lookBuilt(now);
    }
    if (g_wiresOn && now - g_wiresAt >= (g_expect.empty() ? seconds(2) : seconds(1))) {
        g_wiresAt = now;
        lookWires(now);
    }
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        publish();
        if (g_toldValuesCount || g_toldOpen || g_toldJobs || g_toldWires || g_gotValues || g_gotOpen || g_gotJobs || g_gotWires) {
            std::scoped_lock lock(g_mtx);
            if (!g_debug.empty()) LOG_I(Sync, "{}", g_debug.front());
        }
    }
}

void clear() {
    g_active = false;
    // A guest's own numbers come back: its save is its own again.
    int back = 0;
    for (const auto& [id, values] : g_ownValues) {
        auto* ref = refOf(id);
        if (!ref) continue;
        for (const auto& [avId, had] : values) {
            if (avId == g_ownedValue) continue;  // a settlement the host shared stays ours to use
            auto* form = RE::TESForm::GetFormByID(avId);
            if (auto* av = form ? form->As<RE::ActorValueInfo>() : nullptr) {
                ref->SetActorValue(*av, had);
                ++back;
            }
        }
    }
    if (back) LOG_I(Sync, "settlements: the session is over; {} values of our own game are put back as they were", back);
    g_toldValues.clear();
    g_wantValues.clear();
    g_ownValues.clear();
    g_ownedAsked.clear();
    g_open.clear();
    g_owner.clear();
    g_quiet.clear();
    g_wires.clear();
    g_expect.clear();
    g_waiting.clear();
    g_we = kNoPlayer;
    {
        std::scoped_lock lock(g_mtx);
        g_out.clear();
    }
    publish();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

void hostPlaceActor(const WorkshopChange& c) {
    if (!g_on || !g_installed || !g_turrets || !g_weHost || c.maker == kNoPlayer || !c.ref) return;
    if (workshop::oursOf(c.maker, c.ref)) return;
    const bool sent = placeActor(c.base, [c](std::uint32_t id) {
        auto* ref = refOf(id);
        if (!id || !ref) {
            LOG_W(Sync, "settlements: the game placed no actor of record {:08X} for player {}'s {:08X}; it only stands in "
                        "their game",
                  c.base, static_cast<int>(c.maker), c.ref);
            return;
        }
        constexpr float kDegrees = 57.29578f;
        scriptSetPosition(ref, c.pos.x, c.pos.y, c.pos.z);
        scriptSetAngle(ref, c.angle.x * kDegrees, c.angle.y * kDegrees, c.angle.z * kDegrees);
        const bool tied = workshop::tie(ref, c.workshop);
        workshop::adopt(c.maker, c.ref, id, c.base, c.workshop);
        hostBuilt(id, c.workshop);
        SettlementFact f;
        f.kind = FactKind::Link;
        f.subject = {c.maker, c.ref};
        f.x = {kNoPlayer, id};
        queue(f);
        ++g_toldLinks;
        ++g_turretsPlaced;
        LOG_I(Sync, "settlements: player {} built {} ({:08X} in their game); ours is {:08X} at ({:.0f}, {:.0f}, {:.0f}){}; it "
                    "fights in our game and every guest sees ours",
              static_cast<int>(c.maker), nameOfRef(ref), c.ref, id, c.pos.x, c.pos.y, c.pos.z,
              tied ? ", tied to the workbench" : ", NOT tied to a workbench");
    });
    if (!sent)
        LOG_W(Sync, "settlements: could not ask the game for an actor of record {:08X} (player {}'s {:08X})", c.base,
              static_cast<int>(c.maker), c.ref);
}

void hostBuilt(std::uint32_t ours, std::uint32_t bench) {
    if (!g_on || !g_installed || !g_hostCounts || !g_weHost || !ours || !bench || bench >= kMade) return;
    intro_skip::runConsole(
        std::format("cqf WorkshopParent \"WorkshopParentScript.BuildObjectPUBLIC\" {:08X} {:08X}", ours, bench));
    ++g_counted;
    if (logNow())
        LOG_D(Sync, "settlements: our copy {:08X} of a guest's object is reported to the settlement script of workbench {:08X}",
              ours, bench);
}

void hostRemoved(std::uint32_t ours, std::uint32_t bench) {
    if (!g_on || !g_installed || !g_hostCounts || !g_weHost || !ours || !bench || bench >= kMade) return;
    intro_skip::runConsole(
        std::format("cqf WorkshopParent \"WorkshopParentScript.RemoveObjectPUBLIC\" {:08X} {:08X}", ours, bench));
}

}  // namespace wp::plugin::settlements
