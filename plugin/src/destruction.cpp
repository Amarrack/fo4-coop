#include "destruction.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "objects.h"
#include "puppets.h"

namespace wp::plugin::destruction {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr float       kRangeMeters = 50.0f;
constexpr int         kAsksPerTick = 10;   // Papyrus questions started per 100 ms
constexpr int         kMaxInFlight = 40;
constexpr int         kMaxPushes = 40;     // DamageObject calls for one reference before giving up
constexpr std::size_t kMaxTracked = 600;

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false};
std::mutex               g_mtx;  // g_out
std::vector<Destruction> g_out;

// Game thread only.
struct Track {
    int               stage = -1;          // our game's stage, -1 = not asked yet
    float             health = -1.0f;      // the reference's own health record, -1 = none
    const void*       damage = nullptr;    // its object-health record (there once it is damaged)
    const void*       model = nullptr;     // its 3D: a new stage often swaps the model
    bool              asking = false;
    clock::time_point nextAsk{}, seen{};
};
struct Goal {
    std::uint8_t      stage = 0;
    PlayerId          from = kNoPlayer;
    int               pushes = 0;
    bool              asking = false;
    clock::time_point nextAt{};
};
std::unordered_map<std::uint32_t, Track>        g_track;
std::unordered_map<std::uint32_t, std::uint8_t> g_known;   // highest stage the others know (told or heard)
std::unordered_map<std::uint32_t, Goal>         g_goals;   // others' stages our game has not reached yet
std::unordered_map<std::uint32_t, clock::time_point> g_quietUntil;  // we are damaging it ourselves: say nothing yet
clock::time_point g_scanAt{}, g_tickAt{}, g_summaryAt{};
int               g_inFlight = 0;
std::uint32_t     g_gen = 1;   // a new session forgets answers to questions asked in the last one
std::uint64_t     g_asked = 0, g_noAnswer = 0, g_sent = 0, g_got = 0, g_pushes = 0, g_reached = 0, g_gaveUp = 0,
                  g_healthHints = 0;
int               g_logs = 0;

bool logMore() {
    if (g_logs >= 400) return false;
    ++g_logs;
    return true;
}

RE::TESObjectREFR* refById(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? ref : nullptr;
}

bool loaded(RE::TESObjectREFR* ref) { return ref && !ref->IsDisabled() && ref->parentCell && ref->Get3D(); }

const RE::DestructibleObjectData* dataOf(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    const auto* d = base ? base->As<RE::BGSDestructibleObjectForm>() : nullptr;
    return d && d->data && d->data->numStages > 0 ? d->data : nullptr;
}

std::string nameOf(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (!base) return "unknown";
    const auto name = RE::TESFullName::GetFullName(*base);
    return name.empty() ? std::format("{:08X}", base->GetFormID()) : std::format("{:08X} '{}'", base->GetFormID(), name);
}

float healthRecord(RE::TESObjectREFR* ref) {
    if (!ref->extraList) return -1.0f;
    auto* h = ref->extraList->GetByType<RE::ExtraHealth>();
    return h ? h->health : -1.0f;
}

// The object-health record a breakable thing gets once it is damaged. Only whether it is
// there (and which one) is looked at: its layout is not known.
const void* damageRecord(RE::TESObjectREFR* ref) {
    return ref->extraList ? static_cast<const void*>(ref->extraList->GetByType(RE::EXTRA_DATA_TYPE::kObjectHealth)) : nullptr;
}

// The game says "-1" for a thing never damaged: whole is 0 here.
std::uint8_t normalise(int stage) { return static_cast<std::uint8_t>(std::clamp(stage, 0, 255)); }

void report(std::uint32_t id, std::uint8_t stage, RE::TESObjectREFR* ref) {
    g_known[id] = stage;
    {
        std::scoped_lock lock(g_mtx);
        if (g_out.size() < 256) g_out.push_back({kNoPlayer, id, stage});
    }
    ++g_sent;
    if (logMore())
        LOG_I(Sync, "destruction: {:08X} ({}) reached stage {} in our game; the others are told", id, nameOf(ref), static_cast<int>(stage));
}

// What our game says about one of the things we watch.
void answered(std::uint32_t id, std::uint32_t gen, bool ok, int raw) {
    if (gen != g_gen) return;
    g_inFlight = std::max(0, g_inFlight - 1);
    auto it = g_track.find(id);
    if (it == g_track.end()) return;
    auto& t = it->second;
    t.asking = false;
    if (!ok) {
        ++g_noAnswer;
        t.nextAsk = clock::now() + seconds(10);
        if (g_noAnswer <= 10)
            LOG_W(Sync, "destruction: no stage from the game for {:08X} ({}); asked again in 10 s", id, nameOf(refById(id)));
        return;
    }
    const auto stage = normalise(raw);
    if (t.stage >= 0 && stage != t.stage && logMore())
        LOG_I(Sync, "destruction: {:08X} ({}) went from stage {} to {} (the game said {})", id, nameOf(refById(id)), t.stage,
              static_cast<int>(stage), raw);
    t.stage = stage;
}

void ask(std::uint32_t id, RE::TESObjectREFR* ref, Track& t, clock::time_point now) {
    const auto gen = g_gen;
    t.asking = true;
    ++g_inFlight;
    ++g_asked;
    if (!scriptDestructionStage(ref, [id, gen](bool ok, int stage) { answered(id, gen, ok, stage); })) {
        t.asking = false;
        --g_inFlight;
        t.nextAsk = now + seconds(10);
    }
}

// The breakable things around our character, and which of them to ask about now.
void watch(clock::time_point now) {
    if (now - g_scanAt >= seconds(1)) {
        g_scanAt = now;
        for (const auto& r : objects::nearbyBreakables(kRangeMeters)) {
            const auto id = r->GetFormID();
            auto [it, added] = g_track.try_emplace(id);
            it->second.seen = now;
            if (added) {
                if (g_track.size() > kMaxTracked) {
                    g_track.erase(it);
                    continue;
                }
                it->second.health = healthRecord(r.get());
                it->second.damage = damageRecord(r.get());
                it->second.model = r->Get3D();
                // Spread the first questions over two seconds.
                it->second.nextAsk = now + milliseconds((id % 20) * 100);
            }
        }
        // Gone out of range or out of the world for a while: forget it (it is asked again on return).
        for (auto it = g_track.begin(); it != g_track.end();) {
            if (!it->second.asking && now - it->second.seen > seconds(15)) it = g_track.erase(it);
            else ++it;
        }
    }

    // Ready to ask: the closest-to-due first.
    std::vector<std::pair<clock::time_point, std::uint32_t>> due;
    for (auto& [id, t] : g_track) {
        if (t.asking) continue;
        auto* ref = refById(id);
        if (!ref) continue;
        // Its health record changed (hit, or burning): ask now.
        const float h = healthRecord(ref);
        if (h != t.health) {
            if (g_healthHints++ < 20)
                LOG_I(Sync, "destruction: {:08X} ({}) health record {} -> {}", id, nameOf(ref), t.health, h);
            t.health = h;
            t.nextAsk = now;
        }
        // Damaged (it got an object-health record) or a new model (a new stage): ask now,
        // not at the next round (Dec 21 test: a car blew up on the host's screen and only
        // later on the guest's).
        const void* dmg = damageRecord(ref);
        const void* model = ref->Get3D();
        if (dmg != t.damage || (model && t.model && model != t.model)) {
            if (g_healthHints++ < 40)
                LOG_I(Sync, "destruction: {:08X} ({}) {}; asking its stage now", id, nameOf(ref),
                      dmg != t.damage ? (dmg ? "got a damage record" : "lost its damage record") : "has a new model");
            t.nextAsk = now;
        }
        t.damage = dmg;
        if (model) t.model = model;
        if (t.nextAsk <= now) due.push_back({t.nextAsk, id});
    }
    std::sort(due.begin(), due.end());
    int asked = 0;
    for (const auto& entry : due) {
        const auto id = entry.second;
        if (asked >= kAsksPerTick || g_inFlight >= kMaxInFlight) break;
        auto& t = g_track[id];
        auto* ref = refById(id);
        // Something burning goes on changing by itself: watch it closely until it is done.
        const bool busy = t.stage > 0 || t.health >= 0.0f || t.damage;
        t.nextAsk = now + (busy ? milliseconds(250) : seconds(1));
        // A wreck that blew up may be switched off by the game; its stage still counts.
        if (!ref || (!loaded(ref) && t.stage <= 0)) continue;
        ask(id, ref, t, now);
        ++asked;
    }

    // What our game reached that the others don't know yet.
    for (auto& [id, t] : g_track) {
        if (t.stage <= 0) continue;
        const auto stage = static_cast<std::uint8_t>(t.stage);
        if (auto k = g_known.find(id); k != g_known.end() && k->second >= stage) continue;
        if (auto q = g_quietUntil.find(id); q != g_quietUntil.end() && q->second > now) continue;
        report(id, stage, refById(id));
    }
}

// Others' stages: our game is pushed until it is as far.
void push(clock::time_point now) {
    for (auto it = g_goals.begin(); it != g_goals.end();) {
        const auto id = it->first;
        auto& g = it->second;
        if (g.asking || g.nextAt > now) {
            ++it;
            continue;
        }
        auto* ref = refById(id);
        if (!loaded(ref)) {  // waits for it to load here
            g.nextAt = now + seconds(1);
            ++it;
            continue;
        }
        if (g.pushes >= kMaxPushes) {
            ++g_gaveUp;
            LOG_W(Sync, "destruction: {:08X} ({}) did not reach stage {} after {} hits; given up", id, nameOf(ref), static_cast<int>(g.stage),
                  g.pushes);
            it = g_goals.erase(it);
            continue;
        }
        g.asking = true;
        const auto gen = g_gen;
        const bool sent = scriptDestructionStage(ref, [id, gen](bool ok, int raw) {
            if (gen != g_gen) return;
            auto git = g_goals.find(id);
            if (git == g_goals.end()) return;
            auto& goal = git->second;
            goal.asking = false;
            const auto at = clock::now();
            if (!ok) {
                goal.nextAt = at + seconds(2);
                ++goal.pushes;
                return;
            }
            auto* here = refById(id);
            const auto stage = normalise(raw);
            if (auto t = g_track.find(id); t != g_track.end()) t->second.stage = std::max<int>(t->second.stage, stage);
            if (stage >= goal.stage) {
                ++g_reached;
                if (logMore())
                    LOG_I(Sync, "destruction: {:08X} ({}) is at stage {} here too ({} hits)", id, nameOf(here), static_cast<int>(stage), goal.pushes);
                g_goals.erase(git);
                return;
            }
            // A fifth of its health at a time: it reaches the next stage and the game's own
            // fire takes it on from there, without jumping far past where the others are.
            // The last stage (blown up, wrecked) can't be overshot: it gets all at once.
            const auto* data = dataOf(here);
            const float full = data && data->health > 0 ? static_cast<float>(data->health) : 100.0f;
            const bool last = data && goal.stage + 1 >= data->numStages;
            const float damage = last ? full + 1.0f : full * 0.2f + 1.0f;
            g_quietUntil[id] = at + milliseconds(1500);
            if (here && scriptDamageObject(here, damage)) {
                ++g_pushes;
                if (goal.pushes == 0 && logMore())
                    LOG_I(Sync, "destruction: {} says {:08X} ({}) is at stage {}; ours is at {}: damaging it ({} a hit of {}{})",
                          goal.from == kNoPlayer ? std::string("from before we joined,")
                                                 : std::format("player {}", static_cast<int>(goal.from)),
                          id, nameOf(here), static_cast<int>(goal.stage), static_cast<int>(stage), damage, full,
                          last ? "; its last stage, so all at once" : "");
            }
            ++goal.pushes;
            goal.nextAt = at + milliseconds(150);
        });
        if (!sent) {
            g.asking = false;
            g.nextAt = now + seconds(2);
            ++g.pushes;
        }
        ++it;
    }
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncDestruction; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "destruction: sync_destruction 0; burning and exploding barrels, cars... are not shared");
        return;
    }
    LOG_I(Sync, "destruction: watching the breakable things within {} m of our character (sync_destruction = 1)", kRangeMeters);
}

std::vector<Destruction> take() {
    g_active = true;
    std::vector<Destruction> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const Destruction& d) {
    if (!g_on || !d.ref || !d.stage) return;
    ++g_got;
    auto& known = g_known[d.ref];
    known = std::max(known, d.stage);
    auto [it, added] = g_goals.try_emplace(d.ref);
    if (!added && it->second.stage >= d.stage) return;
    if (added && g_goals.size() > 4000) {
        g_goals.erase(it);
        return;
    }
    it->second.stage = d.stage;
    it->second.from = d.player;
    it->second.pushes = 0;
    if (logMore()) {
        auto* ref = refById(d.ref);
        LOG_I(Sync, "destruction: {} says {:08X} ({}) is at stage {}{}",
              d.player == kNoPlayer ? std::string("the host (from before we joined)")
                                    : std::format("player {}", static_cast<int>(d.player)),
              d.ref, nameOf(ref), static_cast<int>(d.stage), loaded(ref) ? "" : "; not loaded here, done when it loads");
    }
}

int stageHere(std::uint32_t id) {
    if (!g_on) return -1;
    const auto it = g_track.find(id);
    if (it == g_track.end() || it->second.stage < 0 || !loaded(refById(id))) return -1;
    return it->second.stage;
}

std::vector<std::pair<std::uint32_t, std::uint8_t>> stagesHere() {
    std::vector<std::pair<std::uint32_t, std::uint8_t>> out;
    if (!g_on) return out;
    for (const auto& [id, t] : g_track)
        if (id < 0xFF000000u && t.stage >= 0 && loaded(refById(id))) out.emplace_back(id, normalise(t.stage));
    return out;
}

void onFrame() {
    if (!g_on || !g_active) return;
    const auto now = clock::now();
    if (now - g_tickAt < milliseconds(100)) return;
    g_tickAt = now;
    watch(now);
    push(now);
    for (auto it = g_quietUntil.begin(); it != g_quietUntil.end();) {
        if (it->second <= now) it = g_quietUntil.erase(it);
        else ++it;
    }
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        if (g_sent || g_got || g_asked)
            LOG_I(Sync, "destruction: so far {} watched now, {} questions ({} unanswered), {} stages told, {} heard ({} "
                        "reached here with {} hits, {} given up), {} still to reach",
                  g_track.size(), g_asked, g_noAnswer, g_sent, g_got, g_reached, g_pushes, g_gaveUp, g_goals.size());
    }
}

void clear() {
    g_active = false;
    ++g_gen;
    g_inFlight = 0;
    g_track.clear();
    g_known.clear();
    g_goals.clear();
    g_quietUntil.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::destruction
