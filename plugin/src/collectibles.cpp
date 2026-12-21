#include "collectibles.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::collectibles {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;
// The 20 bobbleheads of Fallout4.esm (MISC records, one after the other).
constexpr std::uint32_t kFirstBobblehead = 0x00178B51u, kLastBobblehead = 0x00178B64u;
// A book's flags (DNAM): what reading it does.
constexpr std::uint8_t kAdvanceValue = 0x01, kAddSpell = 0x04, kAddPerk = 0x10;

std::atomic<bool> g_on{true}, g_fallback{true}, g_active{false}, g_installed{false};
std::mutex                        g_mtx;     // g_out, g_known
std::vector<Found>                g_out;
std::unordered_set<std::uint32_t> g_known;   // records the party has this session: never reported or given twice
std::atomic<std::uint64_t>        g_seen{0}, g_sent{0};

// Game thread only.
struct Pending {
    std::uint32_t        item = 0;
    clock::time_point    lookAt{};
    RE::ActorValueInfo*  value = nullptr;   // the stat it should raise (SPECIAL bobblehead, "You're SPECIAL!")
    float                valueBefore = 0.f;
    std::string          what;
};
std::vector<Pending> g_pending;
// A world copy of a record the party already had that our character picked up anyway:
// taken back out (any thread fills it, the game thread empties it; under g_mtx).
struct Extra {
    std::uint32_t item = 0, ref = 0;
    float         statBefore = -1.f;   // its SPECIAL stat when the pick-up was seen, -1 = none
};
std::vector<Extra>   g_extra;
// What a SPECIAL stat was right before our character picked up such an extra copy (game thread).
struct StatWatch {
    std::uint32_t       item = 0;
    RE::ActorValueInfo* value = nullptr;
    float               before = 0.f;
    clock::time_point   lookAt{};
};
std::vector<StatWatch> g_statWatch;
std::uint64_t          g_extraTaken = 0, g_switchedOff = 0;
int                  g_perkCheck = -1;     // -1: not looked yet; 1: GetPerkRank tells; 0: it can't be trusted
bool                 g_perkCalls = false;  // the Address Library knows AddPerk and GetPerkRank
std::uint64_t        g_got = 0, g_given = 0, g_had = 0, g_took = 0, g_helped = 0, g_unknown = 0;
int                  g_logs = 0, g_hudShown = 0, g_hudHeld = 0;
clock::time_point    g_hudWindow{}, g_summaryAt{};

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return std::format("{:08X}", formId);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

std::string shortName(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", formId) : std::string(name);
}

// The console wants an id that starts with a letter in quotes.
std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

bool isBobblehead(const RE::TESForm* f) {
    const auto id = f ? f->GetFormID() : 0u;
    return id >= kFirstBobblehead && id <= kLastBobblehead && f->Is(RE::ENUM_FORM_ID::kMISC);
}

// A book that does something when read: a magazine (perk), "You're SPECIAL!" (a stat), a spell.
const RE::TESObjectBOOK* asMagazine(const RE::TESForm* f) {
    const auto* book = f ? f->As<RE::TESObjectBOOK>() : nullptr;
    if (!book) return nullptr;
    const auto flags = static_cast<std::uint8_t>(book->data.flags);
    if ((flags & kAddPerk) && book->data.teaches.perk) return book;
    if ((flags & kAdvanceValue) && book->data.teaches.actorValueToAdvance) return book;
    if ((flags & kAddSpell) && book->data.teaches.spell) return book;
    return nullptr;
}

RE::BGSPerk* perkOf(const RE::TESObjectBOOK* book) {
    return book && (static_cast<std::uint8_t>(book->data.flags) & kAddPerk) ? book->data.teaches.perk : nullptr;
}

bool isCollectible(const RE::TESForm* f) { return isBobblehead(f) || asMagazine(f) != nullptr; }

// The SPECIAL stat a bobblehead raises; nullptr for the skill and weapon ones.
RE::ActorValueInfo* specialOf(std::uint32_t id) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs) return nullptr;
    switch (id) {
        case 0x00178B63u: return avs->strength;
        case 0x00178B5Du: return avs->perception;
        case 0x00178B55u: return avs->endurance;
        case 0x00178B54u: return avs->charisma;
        case 0x00178B58u: return avs->intelligence;
        case 0x00178B51u: return avs->agility;
        case 0x00178B5Au: return avs->luck;
        default: return nullptr;
    }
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

// Whether GetPerkRank can be trusted: it must exist, and must not say that our character
// has the perk of nearly every magazine of the game (that would mean "rank 0" is not "none").
bool perkRankWorks(RE::PlayerCharacter* player) {
    if (g_perkCheck >= 0) return g_perkCheck == 1;
    g_perkCheck = 0;
    if (!g_perkCalls || !player) return false;
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) return false;
    int books = 0, had = 0;
    for (auto* book : data->GetFormArray<RE::TESObjectBOOK>()) {
        auto* perk = perkOf(asMagazine(book));
        if (!perk) continue;
        ++books;
        had += player->GetPerkRank(perk) > 0;
    }
    g_perkCheck = (books > 0 && !(books >= 20 && had * 10 >= books * 9)) ? 1 : 0;
    LOG_I(Sync, "collectibles: {} magazines teach a perk; our character has {} of those perks{}", books, had,
          g_perkCheck ? "" : " (that many can't be right: perks are judged by what we carry instead)");
    return g_perkCheck == 1;
}

// Does our character already have what this record gives?
bool alreadyHas(RE::PlayerCharacter* player, const RE::TESForm* form) {
    if (countHeld(player, form->GetFormID()) > 0) return true;
    if (auto* perk = perkOf(asMagazine(form)); perk && perkRankWorks(player)) return player->GetPerkRank(perk) > 0;
    return false;
}

void showHud(const std::string& text) {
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
        if (!isCollectible(form)) return RE::BSEventNotifyControl::kContinue;
        ++g_seen;
        // Picked up from the world (not out of a container, not given by additem): the
        // reference of the copy that lay there. Ids from FF000000 on are made while playing
        // and mean nothing in another game.
        const std::uint32_t ref = !e.oldContainerFormID && e.referenceFormID && e.referenceFormID < 0xFF000000u
                                      ? e.referenceFormID
                                      : 0u;
        std::scoped_lock lock(g_mtx);
        // Known already: given to us by the party (that additem lands here too), or reported.
        if (!g_known.insert(e.baseObjectFormID).second) {
            if (ref && g_out.size() < 512) {
                // A second world copy of a record the party has: the others switch that copy
                // off too, and ours goes back out of our inventory.
                g_out.push_back({e.baseObjectFormID, false, ref});
                float stat = -1.f;
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (auto* value = specialOf(e.baseObjectFormID); value && player) stat = player->GetBaseActorValue(*value);
                if (g_extra.size() < 64) g_extra.push_back({e.baseObjectFormID, ref, stat});
                LOG_I(Sync, "collectibles: our character picked up world copy {:08X} of {}, which the party already has; "
                            "taking the extra one back out",
                      ref, nameOf(e.baseObjectFormID));
            }
            return RE::BSEventNotifyControl::kContinue;
        }
        if (g_out.size() < 512) g_out.push_back({e.baseObjectFormID, false, ref});
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "collectibles: our character got {} ({}); the whole party gets it", nameOf(e.baseObjectFormID),
                  e.oldContainerFormID ? std::format("out of {:08X}", e.oldContainerFormID)
                  : ref                ? std::format("picked up, world copy {:08X}", ref)
                                       : std::string("picked up"));
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

// A few seconds after the item was added: did it do what it does when picked up?
void look(const Pending& p) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(p.item);
    if (!player || !form) return;
    const auto* book = asMagazine(form);
    if (auto* perk = perkOf(book)) {
        if (!perkRankWorks(player)) {
            LOG_I(Sync, "collectibles: {} was added; whether its perk came with it can't be read here", p.what);
            return;
        }
        if (player->GetPerkRank(perk) > 0) {
            ++g_took;
            LOG_I(Sync, "collectibles: {} took: our character has its perk {:08X} now", p.what, perk->GetFormID());
            return;
        }
        if (!g_fallback) {
            LOG_W(Sync, "collectibles: {} was added but its perk {:08X} did not come with it (collectible_fallback 0)", p.what,
                  perk->GetFormID());
            return;
        }
        player->AddPerk(perk, 0);
        ++g_helped;
        LOG_I(Sync, "collectibles: {} was added but its perk {:08X} did not come with it; added the perk directly (rank now {})",
              p.what, perk->GetFormID(), static_cast<int>(player->GetPerkRank(perk)));
        return;
    }
    if (p.value) {
        const float now = player->GetBaseActorValue(*p.value);
        if (now > p.valueBefore + 0.5f) {
            ++g_took;
            LOG_I(Sync, "collectibles: {} took: the stat went from {:.0f} to {:.0f}", p.what, p.valueBefore, now);
            return;
        }
        if (!g_fallback) {
            LOG_W(Sync, "collectibles: {} was added but the stat stayed at {:.0f} (collectible_fallback 0)", p.what, now);
            return;
        }
        player->SetBaseActorValue(*p.value, p.valueBefore + 1.f);
        ++g_helped;
        LOG_I(Sync, "collectibles: {} was added but the stat stayed at {:.0f}; raised it to {:.0f} directly", p.what, now,
              player->GetBaseActorValue(*p.value));
        return;
    }
    ++g_unknown;
    LOG_I(Sync, "collectibles: {} was added; what it gives can't be read here, so nothing more is done", p.what);
}

// The world's copy another player picked up: switched off in our world, so it can't be
// picked up a second time. Not deleted: it is theirs now.
void switchOff(std::uint32_t refId, const std::string& from) {
    if (!refId || refId >= 0xFF000000u) return;
    auto* form = RE::TESForm::GetFormByID(refId);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref) {
        LOG_D(Sync, "collectibles: {} picked up world copy {:08X}, which our game doesn't have loaded or know", from, refId);
        return;
    }
    if (ref->IsDeleted() || ref->IsDisabled()) {
        LOG_D(Sync, "collectibles: world copy {:08X} that {} picked up is gone here already", refId, from);
        return;
    }
    auto* base = ref->GetObjectReference();
    if (!isCollectible(base)) {
        LOG_W(Sync, "collectibles: {} picked up world copy {:08X}, but ours is {} here, not a collectible; left alone",
              from, refId, base ? nameOf(base->GetFormID()) : std::string("nothing"));
        return;
    }
    const bool sent = scriptEnable(ref, false);
    ++g_switchedOff;
    LOG_I(Sync, "collectibles: {} picked up world copy {:08X} ({}); ours is switched off{}", from, refId,
          nameOf(base->GetFormID()), sent ? "" : " (the script call was refused)");
}

// Our character picked up a world copy of a record the party already had: back out with it.
void takeBackExtra(const Extra& x) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    if (auto* value = specialOf(x.item); value && g_fallback && x.statBefore >= 0.f) {
        // The pick-up may raise the stat a second time (the guest's Perception went up
        // twice on Dec 21): a few seconds on, it is put back to what it was right then.
        g_statWatch.push_back({x.item, value, x.statBefore, clock::now() + std::chrono::seconds(4)});
    }
    if (countHeld(player, x.item) > 1) {
        intro_skip::runConsole(std::format("player.removeitem {} 1", consoleId(x.item)));
        ++g_extraTaken;
        LOG_I(Sync, "collectibles: took the extra {} (world copy {:08X}) back out of our inventory", nameOf(x.item), x.ref);
    } else {
        LOG_I(Sync, "collectibles: picked up world copy {:08X} of {}, but we hold only that one; kept", x.ref,
              nameOf(x.item));
    }
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.shareCollectibles;
    g_fallback = s.collectibleFallback;
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "collectibles: share_collectibles 0; magazines and bobbleheads stay with whoever finds them");
        return;
    }
    g_perkCalls = crash_log::knowsId(RE::ID::Actor::GetPerkRank.id()) && crash_log::knowsId(RE::ID::Actor::AddPerk.id());
    if (!g_perkCalls)
        LOG_W(Sync, "collectibles: the Address Library has no perk calls; a magazine's perk is not checked or added directly");
    const auto id = RE::ID::TESContainerChangedEvent::GetEventSource;
    if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
        LOG_W(Sync, "collectibles: the Address Library has no container event (id {}); magazines and bobbleheads are NOT "
                    "shared",
              id.id());
        g_on = false;
        return;
    }
    auto* source = RE::TESContainerChangedEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "collectibles: the game gave no container event source; magazines and bobbleheads are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "collectibles: watching for magazines and bobbleheads our character gets (share_collectibles = 1)");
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
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!player || !data) return;
    const bool perks = perkRankWorks(player);
    std::vector<Found> found;
    int magazines = 0, bobbleheads = 0;
    for (auto* book : data->GetFormArray<RE::TESObjectBOOK>()) {
        if (!asMagazine(book)) continue;
        auto* perk = perkOf(book);
        const bool has = countHeld(player, book->GetFormID()) > 0 || (perk && perks && player->GetPerkRank(perk) > 0);
        if (!has) continue;
        found.push_back({book->GetFormID(), true});
        ++magazines;
    }
    for (std::uint32_t id = kFirstBobblehead; id <= kLastBobblehead; ++id) {
        auto* form = RE::TESForm::GetFormByID(id);
        if (!isBobblehead(form) || countHeld(player, id) <= 0) continue;
        found.push_back({id, true});
        ++bobbleheads;
    }
    LOG_I(Sync, "collectibles: our save already has {} magazines and carries {} bobbleheads; everyone who joins gets them "
                "(bobbleheads on a display stand are not counted)",
          magazines, bobbleheads);
    std::scoped_lock lock(g_mtx);
    for (const auto& f : found)
        if (g_known.insert(f.item).second && g_out.size() < 2048) g_out.push_back(f);
}

void apply(const Collected& c, const std::string& who) {
    if (!g_on || !c.item) return;
    ++g_got;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* form = RE::TESForm::GetFormByID(c.item);
    const std::string from = who.empty() ? std::string("the party (from before)") : who;
    switchOff(c.ref, from);
    if (!player || !isCollectible(form)) {
        LOG_W(Sync, "collectibles: {} has {}, which our game doesn't know as a magazine or bobblehead; skipped", from,
              nameOf(c.item));
        return;
    }
    {
        std::scoped_lock lock(g_mtx);
        if (!g_known.insert(c.item).second) {
            ++g_had;
            LOG_D(Sync, "collectibles: {} has {}; we have it already this session", from, nameOf(c.item));
            return;
        }
    }
    if (alreadyHas(player, form)) {
        ++g_had;
        LOG_I(Sync, "collectibles: {} has {}; our character has it already", from, nameOf(c.item));
        return;
    }
    Pending p;
    p.item = c.item;
    p.what = nameOf(c.item);
    if (isBobblehead(form)) p.value = specialOf(c.item);
    else if (const auto* book = asMagazine(form); book && (static_cast<std::uint8_t>(book->data.flags) & kAdvanceValue))
        p.value = book->data.teaches.actorValueToAdvance;
    if (p.value) p.valueBefore = player->GetBaseActorValue(*p.value);
    // Added the way a pick-up adds it: the game (and the bobblehead's own script) reacts.
    intro_skip::runConsole(std::format("player.additem {} 1", consoleId(c.item)));
    ++g_given;
    LOG_I(Sync, "collectibles: {} has {}; given to our character too{}", from, p.what,
          p.value ? std::format(" (stat before: {:.0f})", p.valueBefore) : std::string());
    showHud(std::format("{} found {}: you have it too", who.empty() ? std::string("The party") : who, shortName(c.item)));
    p.lookAt = clock::now() + std::chrono::seconds(4);
    g_pending.push_back(std::move(p));
}

void onFrame() {
    if (!g_on) return;
    const auto now = clock::now();
    std::vector<Extra> extras;
    {
        std::scoped_lock lock(g_mtx);
        extras.swap(g_extra);
    }
    for (const auto& x : extras) takeBackExtra(x);
    for (auto it = g_statWatch.begin(); it != g_statWatch.end();) {
        if (now < it->lookAt) {
            ++it;
            continue;
        }
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (player) {
            const float stat = player->GetBaseActorValue(*it->value);
            if (stat > it->before + 0.5f) {
                player->SetBaseActorValue(*it->value, it->before);
                LOG_I(Sync, "collectibles: the extra {} raised the stat to {:.0f}; put back to {:.0f}", nameOf(it->item),
                      stat, it->before);
            } else {
                LOG_I(Sync, "collectibles: the extra {} left the stat at {:.0f}", nameOf(it->item), stat);
            }
        }
        it = g_statWatch.erase(it);
    }
    for (auto it = g_pending.begin(); it != g_pending.end();) {
        if (now < it->lookAt) {
            ++it;
            continue;
        }
        look(*it);
        it = g_pending.erase(it);
    }
    if (g_hudHeld > 0 && now - g_hudWindow > std::chrono::seconds(8)) {
        RE::SendHUDMessage::ShowHUDMessage(
            std::format("You also got {} more magazines and bobbleheads the party had", g_hudHeld).c_str(), nullptr, false,
            true);
        g_hudHeld = 0;
        g_hudWindow = now;
        g_hudShown = 1;
    }
    if (g_active && now - g_summaryAt > std::chrono::seconds(60)) {
        g_summaryAt = now;
        LOG_D(Sync, "collectibles: so far {} of ours seen and {} reported; {} heard from the party, {} given here ({} took by "
                    "themselves, {} helped directly, {} can't be checked), {} we had already",
              g_seen.load(), g_sent.load(), g_got, g_given, g_took, g_helped, g_unknown, g_had);
        LOG_D(Sync, "collectibles: world copies others picked up switched off here: {}; extra copies of ours taken back: {}",
              g_switchedOff, g_extraTaken);
    }
}

void clear() {  // game thread (posted by the session when it ends)
    g_active = false;
    g_pending.clear();
    g_statWatch.clear();
    g_hudHeld = 0;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_extra.clear();
    g_known.clear();
}

}  // namespace wp::plugin::collectibles
