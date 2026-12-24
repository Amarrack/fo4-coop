#include "papers.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::papers {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;
// A book's flags (DNAM): what reading it does. Those books are collectibles.h's.
constexpr std::uint8_t kAdvanceValue = 0x01, kAddSpell = 0x04, kAddPerk = 0x10;

std::atomic<bool> g_on{true}, g_news{true}, g_together{true}, g_active{false}, g_installed{false};
std::atomic<bool> g_canPlaying{false}, g_canPlay{false};
std::mutex                        g_mtx;     // g_out, g_known, g_skip, g_debug
std::vector<Found>                g_out;
std::unordered_set<std::uint32_t> g_known;   // records the party has this session: never reported or given twice
std::unordered_set<std::uint32_t> g_skip;    // INI paper_skip
std::vector<std::string>          g_debug;
std::atomic<std::uint64_t>        g_seen{0}, g_sent{0};

// Game thread only.
std::unordered_set<std::uint32_t> g_played;  // holotapes known as played this session (ours or the party's)
bool                              g_baseline = false;
clock::time_point                 g_lookAt{}, g_hudWindow{}, g_debugAt{};
std::uint64_t                     g_got = 0, g_given = 0, g_had = 0, g_switchedOff = 0, g_playedOurs = 0, g_playedTheirs = 0,
                                  g_started = 0;
int                               g_logs = 0, g_hudShown = 0, g_hudHeld = 0;

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

std::string shortName(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::string("a holotape") : std::string(name);
}

// The console wants an id that starts with a letter in quotes.
std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

RE::BGSNote* asHolotape(RE::TESForm* f) { return f ? f->As<RE::BGSNote>() : nullptr; }

// A book that is only there to be read: not a magazine, "You're SPECIAL!" or a spell book.
bool isNote(const RE::TESForm* f) {
    const auto* book = f ? f->As<RE::TESObjectBOOK>() : nullptr;
    if (!book) return false;
    const auto flags = static_cast<std::uint8_t>(book->data.flags);
    if ((flags & kAddPerk) && book->data.teaches.perk) return false;
    if ((flags & kAdvanceValue) && book->data.teaches.actorValueToAdvance) return false;
    if ((flags & kAddSpell) && book->data.teaches.spell) return false;
    return true;
}

// Ids from FF000000 on are made while playing and mean nothing in another game.
bool isPaper(const RE::TESForm* f) {
    if (!f || f->GetFormID() >= 0xFF000000u) return false;
    return f->Is(RE::ENUM_FORM_ID::kNOTE) || isNote(f);
}

int countHeld(RE::TESObjectREFR* ref, std::uint32_t id) {
    auto* inv = ref ? ref->inventoryList : nullptr;
    if (!inv) return 0;
    int n = 0;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data) {
        if (!item.object || item.object->GetFormID() != id) continue;
        int stacks = 0;
        for (auto* st = item.stackData.get(); st && stacks < 4096; st = st->nextStack.get(), ++stacks)
            n += static_cast<int>(st->count);
    }
    return n;
}

// Every holotape and note an inventory holds (records, each once).
std::vector<std::uint32_t> papersHeld(RE::TESObjectREFR* ref, bool holotapesOnly) {
    std::vector<std::uint32_t> out;
    auto* inv = ref ? ref->inventoryList : nullptr;
    if (!inv) return out;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data) {
        if (!item.object || !item.stackData.get() || !isPaper(item.object)) continue;
        if (holotapesOnly && !item.object->Is(RE::ENUM_FORM_ID::kNOTE)) continue;
        if (out.size() < 4096) out.push_back(item.object->GetFormID());
    }
    return out;
}

void showHud(const std::string& text) {
    if (!g_news) return;
    const auto now = clock::now();
    if (now - g_hudWindow > std::chrono::seconds(8)) {
        g_hudWindow = now;
        g_hudShown = 0;
    }
    if (g_hudShown >= 3) {
        ++g_hudHeld;  // many at once (joining): one line for all of them afterwards
        return;
    }
    ++g_hudShown;
    RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
}

// The game tells every sink about every move of items from one inventory to another.
class Sink final : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& e,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        if (!g_on.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
            return RE::BSEventNotifyControl::kContinue;
        if (e.newContainerFormID != kPlayerRef || e.oldContainerFormID == kPlayerRef || e.itemCount <= 0 ||
            !e.baseObjectFormID)
            return RE::BSEventNotifyControl::kContinue;
        auto* form = RE::TESForm::GetFormByID(e.baseObjectFormID);
        if (!isPaper(form)) return RE::BSEventNotifyControl::kContinue;
        ++g_seen;
        // Picked up from the world (not out of a container, not given by additem): the
        // reference of the copy that lay there.
        const std::uint32_t ref = !e.oldContainerFormID && e.referenceFormID && e.referenceFormID < 0xFF000000u
                                      ? e.referenceFormID
                                      : 0u;
        std::scoped_lock lock(g_mtx);
        if (g_skip.contains(e.baseObjectFormID)) return RE::BSEventNotifyControl::kContinue;
        // Known already: given to us by the party (that additem lands here too), or reported.
        // A world copy of it is still told, so the others switch theirs off.
        const bool news = g_known.insert(e.baseObjectFormID).second;
        if (!news && !ref) return RE::BSEventNotifyControl::kContinue;
        if (g_out.size() < 2048) g_out.push_back({e.baseObjectFormID, PaperWhat::Found, false, ref});
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "papers: our character got {} ({}){}", nameOf(e.baseObjectFormID),
                  e.oldContainerFormID ? std::format("out of {:08X}", e.oldContainerFormID)
                  : ref                ? std::format("picked up, world copy {:08X}", ref)
                                       : std::string("handed over"),
                  news ? "; the whole party gets a copy" : ", which the party has already; the others switch that copy off");
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

// The world's copy another player picked up: switched off in our world, so it is not lying
// there a second time. Not deleted: it is theirs now.
void switchOff(std::uint32_t refId, const std::string& from) {
    if (!refId || refId >= 0xFF000000u) return;
    auto* form = RE::TESForm::GetFormByID(refId);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
        LOG_D(Sync, "papers: world copy {:08X} that {} picked up is not in our game or gone here already", refId, from);
        return;
    }
    auto* base = ref->GetObjectReference();
    if (!isPaper(base)) {
        LOG_W(Sync, "papers: {} picked up world copy {:08X}, but ours is {} here, not a holotape or note; left alone", from,
              refId, base ? nameOf(base->GetFormID()) : std::string("nothing"));
        return;
    }
    const bool sent = scriptEnable(ref, false);
    ++g_switchedOff;
    LOG_I(Sync, "papers: {} picked up world copy {:08X} ({}); ours is switched off{}", from, refId, nameOf(base->GetFormID()),
          sent ? "" : " (the script call was refused)");
}

void queuePlayed(std::uint32_t item) {
    std::scoped_lock lock(g_mtx);
    if (g_skip.contains(item)) return;
    if (g_out.size() < 2048) g_out.push_back({item, PaperWhat::Read, false, 0});
}

// Once a second: which holotape is our character playing, which got its "played" mark?
void lookForPlayed(RE::PlayerCharacter* player) {
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) return;
    std::vector<RE::BGSNote*> news;
    int tapes = 0;
    for (auto* tape : data->GetFormArray<RE::BGSNote>()) {
        if (!tape || ++tapes > 4096) break;
        if (tape->hasBeenRead && g_played.insert(tape->GetFormID()).second && g_baseline) news.push_back(tape);
    }
    if (g_canPlaying)
        for (const auto id : papersHeld(player, true)) {
            if (g_played.contains(id)) continue;
            auto* tape = asHolotape(RE::TESForm::GetFormByID(id));
            if (!tape || !player->IsHolotapePlaying(tape)) continue;
            g_played.insert(id);
            news.push_back(tape);
        }
    if (!g_baseline) {
        g_baseline = true;
        LOG_I(Sync, "papers: {} holotape records in this game, {} of them marked as played in our save (those are not news)",
              tapes, g_played.size());
        return;
    }
    for (auto* tape : news) {
        ++g_playedOurs;
        queuePlayed(tape->GetFormID());
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "papers: our character plays holotape {} (kind {}) for the first time this session; the party is told",
                  nameOf(tape->GetFormID()), static_cast<int>(tape->type));
        }
    }
}

void refreshDebug() {
    std::vector<std::string> lines;
    lines.push_back(std::format("papers: share_papers {}, listen together {}; ours seen {}, reported {}; heard from the party {}, "
                                "copies given here {}, had already {}, world copies switched off {}; holotapes played: ours {}, "
                                "the party's {} ({} started here)",
                                g_on.load(), g_together.load(), g_seen.load(), g_sent.load(), g_got, g_given, g_had, g_switchedOff,
                                g_playedOurs, g_playedTheirs, g_started));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.sharePapers;
    g_news = s.paperNews;
    g_together = s.holotapeListenTogether;
    std::scoped_lock lock(g_mtx);
    g_skip.clear();
    for (const auto id : s.paperSkip) g_skip.insert(id);
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "papers: share_papers 0; holotapes and notes stay with whoever finds them");
        return;
    }
    const auto known = [](const auto& id) { return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address()); };
    g_canPlaying = known(RE::ID::PlayerCharacter::IsHolotapePlaying);
    g_canPlay = known(RE::ID::PlayerCharacter::PlayHolotape);
    const auto id = RE::ID::TESContainerChangedEvent::GetEventSource;
    if (!known(id)) {
        LOG_W(Sync, "papers: the Address Library has no container event (id {}); holotapes and notes are NOT shared", id.id());
        g_on = false;
        return;
    }
    auto* source = RE::TESContainerChangedEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "papers: the game gave no container event source; holotapes and notes are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "papers: watching for holotapes and notes our character gets (share_papers = 1); a playing holotape can{} be "
                "seen directly; listening together {} (holotape_listen_together{})",
          g_canPlaying.load() ? "" : " NOT", g_together.load() ? "on" : "off",
          g_canPlay.load() ? "" : "; the game's play call is NOT known");
}

std::vector<Found> take() {
    g_active = g_on.load();
    std::vector<Found> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    g_sent += out.size();
    return out;
}

void reportOwn() {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    const auto held = papersHeld(player, false);
    int told = 0;
    {
        std::scoped_lock lock(g_mtx);
        for (const auto id : held)
            if (!g_skip.contains(id) && g_known.insert(id).second && g_out.size() < 4096) {
                g_out.push_back({id, PaperWhat::Found, true, 0});
                ++told;
            }
    }
    LOG_I(Sync, "papers: our character carries {} holotapes and notes; {} of them are news for the party, which gets a copy of "
                "each",
          held.size(), told);
}

void apply(const Paper& p, const std::string& who) {
    if (!g_on || !p.item) return;
    ++g_got;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(p.item);
    const std::string from = who.empty() ? std::string("the party (from before)") : who;
    if (p.what == PaperWhat::Found) switchOff(p.ref, from);
    if (!player || !isPaper(form)) {
        LOG_W(Sync, "papers: {} has {}, which our game doesn't know as a holotape or note; skipped", from, nameOf(p.item));
        return;
    }
    {
        std::scoped_lock lock(g_mtx);
        if (g_skip.contains(p.item)) return;
    }
    if (p.what == PaperWhat::Read) {
        auto* tape = asHolotape(form);
        if (!tape) return;
        ++g_playedTheirs;
        const bool wasNews = g_played.insert(p.item).second;
        tape->hasBeenRead = true;
        bool started = false;
        // Listening together: only tapes that just play (a voice or a scene), not the ones
        // that open a terminal or a game, and only one we hold and are not playing already.
        const bool plain = tape->type == RE::BGSNote::NOTE_TYPE::kVoice || tape->type == RE::BGSNote::NOTE_TYPE::kScene;
        bool nearby = false;
        for (const auto& [owner, actor] : Puppets::get().bodies()) nearby = nearby || owner == p.player;
        if (g_together && g_canPlay && wasNews && !who.empty() && plain && nearby && countHeld(player, p.item) > 0 &&
            !(g_canPlaying && player->IsHolotapePlaying(tape))) {
            player->PlayHolotape(tape);
            started = true;
            ++g_started;
        }
        LOG_I(Sync, "papers: {} plays holotape {}; marked as played here{}", from, nameOf(p.item),
              started ? ", and started in our Pip-Boy too (holotape_listen_together)" : "");
        if (!who.empty()) showHud(std::format("{} is listening to {}", who, shortName(p.item)));
        return;
    }
    {
        std::scoped_lock lock(g_mtx);
        if (!g_known.insert(p.item).second) {
            ++g_had;
            LOG_D(Sync, "papers: {} has {}; we have it already this session", from, nameOf(p.item));
            return;
        }
    }
    if (countHeld(player, p.item) > 0) {
        ++g_had;
        LOG_I(Sync, "papers: {} has {}; our character carries it already", from, nameOf(p.item));
        return;
    }
    intro_skip::runConsole(std::format("player.additem {} 1", consoleId(p.item)));
    ++g_given;
    LOG_I(Sync, "papers: {} has {}; a copy is given to our character", from, nameOf(p.item));
    showHud(std::format("{} found {}: you have a copy too", who.empty() ? std::string("The party") : who, shortName(p.item)));
}

void onFrame() {
    if (!g_on || !g_installed) return;
    const auto now = clock::now();
    if (g_hudHeld > 0 && now - g_hudWindow > std::chrono::seconds(8)) {
        RE::SendHUDMessage::ShowHUDMessage(std::format("You also got {} more holotapes and notes the party had", g_hudHeld).c_str(),
                                           nullptr, false, true);
        g_hudHeld = 0;
        g_hudWindow = now;
        g_hudShown = 1;
    }
    if (!g_active) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || load_watch::loading()) return;
    if (now - g_lookAt >= std::chrono::seconds(1)) {
        g_lookAt = now;
        lookForPlayed(player);
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        refreshDebug();
    }
}

void clear() {  // game thread (posted by the session when it ends)
    g_active = false;
    g_hudHeld = 0;
    g_played.clear();
    g_baseline = false;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_known.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::papers
