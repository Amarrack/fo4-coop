#include "containers.h"
#include "session_role.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "crash_log.h"
#include "furniture.h"
#include "intro_skip.h"
#include "npcs.h"
#include "objects.h"
#include "rtti_peek.h"
#include "vendors.h"

namespace wp::plugin::containers {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false}, g_truthOn{true}, g_host{false};
std::mutex                     g_mtx;      // g_out, g_outHolds, g_touched
std::vector<ContainerChange>   g_out;
std::vector<ContainerContents> g_outHolds;
std::vector<std::uint32_t>     g_touched;  // containers our own character just took from or put into
std::vector<ContainerChange>   g_outMade;  // moves with a holder the game created while playing: ids to translate
std::atomic<std::uint64_t>   g_seen{0}, g_sent{0}, g_skippedTemp{0}, g_skippedSuit{0}, g_activity{0};

// Game thread only.
std::unordered_map<std::uint32_t, std::vector<ContainerChange>> g_waiting;  // by container not loaded here yet
std::size_t       g_waitingCount = 0;
clock::time_point g_lookAt{}, g_summaryAt{};
std::uint64_t     g_applied = 0, g_late = 0, g_got = 0;
int               g_logs = 0;
// The host's contents are the truth.
std::unordered_map<std::uint32_t, std::uint64_t>     g_told;      // host: what we last told of each container (a hash)
std::unordered_map<std::uint32_t, ContainerContents> g_truth;     // guest: the host's word, not done here yet
std::unordered_map<std::uint32_t, clock::time_point> g_touchedAt; // when we last changed a container ourselves
std::unordered_map<std::uint32_t, int>               g_noList;    // guest: looks at a loaded container with no item list
clock::time_point g_scanAt{};
clock::time_point g_retellAt{};  // host: tell every container again then (a guest's CatchUp)
std::unordered_set<std::uint32_t>                    g_everTouched; // containers a player took from or put into this session
std::unordered_set<std::uint32_t>                    g_heardHost;   // guest: containers the host's own game has spoken for
std::unordered_map<std::uint32_t, clock::time_point> g_firstSeen;   // guest: when a container first came near us
std::uint64_t     g_wordKept = 0, g_wordIgnored = 0;
// Bodies (dead actors) are looted like containers. Dec 20 test: the host looted a raider and
// the guest still saw "Knuckles" on its own body of it: each game had rolled the raider's
// gear itself, and only what the host took out was done on the guest. Now the host's body
// holds the truth, as a container's does. A body the host's game created while playing
// has another id on each PC: the host's id goes over the wire, npcs translates.
std::unordered_map<std::uint32_t, clock::time_point> g_bodySeen;    // host: when a body was first seen dead
// Host: an actor died a moment ago; bodies are looked at five times a second until then.
// Guest: the host's word about a body is waiting for our copy to die; tried as often.
clock::time_point g_bodyFastUntil{}, g_bodyScanAt{};
std::uint64_t     g_bodiesTold = 0, g_bodiesUnknown = 0;
std::uint64_t     g_toldCount = 0, g_truthGot = 0, g_truthSame = 0, g_truthFixed = 0, g_unread = 0, g_emptyUntold = 0;
int               g_truthLogs = 0;
// What living actors carry (npc_loot, NpcLoot): each game rolls a leveled enemy's caps, ammo,
// chems and junk for itself when it makes it, so the host tells what its actors carry and a
// guest's copies carry the same while they live. Weapons and armour are left to NpcGear (what
// is worn and held), and an actor's skin and natural weapons are never touched.
std::atomic<bool> g_npcLoot{true};
std::unordered_map<std::uint32_t, std::uint64_t>              g_toldLoot;  // host: hash of what we last told, by actor
std::unordered_map<std::uint32_t, std::vector<ContainerItem>> g_lootWord;  // guest: the host's word, by OUR id, not done yet
std::vector<NpcLoot> g_outLoot;                                            // under g_mtx
std::uint64_t     g_lootTold = 0, g_lootGot = 0, g_lootSame = 0, g_lootFixed = 0, g_guestBodiesTold = 0;
int               g_lootLogs = 0;

// Can our game change what this holder holds right now? A reference whose place is not
// loaded still exists, but what is done to it then does not last. A vendor's chest is the
// exception: it lies in a place that is never loaded, and the barter screen itself
// changes it there.
bool here(RE::TESObjectREFR* ref) {
    return ref && !ref->IsDeleted() && (ref->Get3D() || vendors::isChest(ref->GetFormID()));
}

// Guest: the host's latest word about each vendor's chest, kept to notice when ours went
// its own way (our game restocked the vendor by its own clock). Dropped whenever the
// chest changes here: the host's next word follows such a change.
std::unordered_map<std::uint32_t, ContainerContents> g_vendorWord;
std::unordered_map<std::uint32_t, int>               g_vendorDrifts;
clock::time_point g_vendorCheckAt{};

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return std::format("{:08X}", formId);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    return base ? nameOf(base->GetFormID()) : std::string("unknown");
}

// The console wants an id that starts with a letter in quotes.
std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

// The game tells every sink about every move of items from one inventory to another.
class Sink final : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& e,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        if (!g_on.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
            return RE::BSEventNotifyControl::kContinue;
        // Only between our own character and something else that holds items. A pick-up
        // from the ground or a drop has no second holder (the loose-object sync has those).
        const bool took = e.newContainerFormID == kPlayerRef && e.oldContainerFormID != 0;
        const bool put = e.oldContainerFormID == kPlayerRef && e.newContainerFormID != 0;
        if (took == put || e.itemCount <= 0 || !e.baseObjectFormID) return RE::BSEventNotifyControl::kContinue;
        const auto other = took ? e.oldContainerFormID : e.newContainerFormID;
        if (other == kPlayerRef) return RE::BSEventNotifyControl::kContinue;
        // The armor pieces and fusion core of a power armor suit move from the frame into
        // our inventory as we get in, and back as we get out: that is the suit, not looting
        // (Dec 21: the guest's copy of the frame was emptied while the host's stand-in
        // stood next to it in loose T-45 pieces). Each stand-in wears its own copy's.
        if (furniture::suitTransfer(other)) {
            g_skippedSuit.fetch_add(1, std::memory_order_relaxed);
            return RE::BSEventNotifyControl::kContinue;
        }
        ++g_seen;
        ++g_activity;
        if (vendors::isChest(other)) vendors::noteTrade(other, e.baseObjectFormID, took ? -e.itemCount : e.itemCount);
        std::scoped_lock lock(g_mtx);
        // A holder the game created while playing has another id in every game: a body of
        // an actor the host's game spawned is translated on the game thread (onFrame).
        if (other >= 0xFF000000u) {
            if (g_outMade.size() < 512) g_outMade.push_back({kNoPlayer, other, e.baseObjectFormID, took ? -e.itemCount : e.itemCount});
            if (g_touched.size() < 512) g_touched.push_back(other);
            return RE::BSEventNotifyControl::kContinue;
        }
        if (g_out.size() < 512) g_out.push_back({kNoPlayer, other, e.baseObjectFormID, took ? -e.itemCount : e.itemCount});
        if (g_touched.size() < 512) g_touched.push_back(other);
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

// Does it to our own container. False when it isn't loaded in our game right now: a
// reference whose place is not loaded (we are in another one, or on a loading screen)
// still exists, but what the console does to it then does not last (Dec 21 test: the host
// looted a container while the guest was loading, and it stayed full for the guest).
bool doNow(const ContainerChange& c, bool late) {
    auto* form = RE::TESForm::GetFormByID(c.container);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!here(ref)) return false;
    g_vendorWord.erase(c.container);
    const auto target = consoleId(c.container);
    const int count = c.count < 0 ? -c.count : c.count;
    intro_skip::runConsole(std::format("{}.{} {:08X} {}", target, c.count < 0 ? "removeitem" : "additem", c.item, count));
    ++g_applied;
    ++g_activity;
    g_late += late;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "containers: {} {} {} x{} {} {:08X} ({}){}; done here too",
              c.player == kNoPlayer ? std::string("earlier in the session someone")
                                    : std::format("player {}", static_cast<int>(c.player)),
              c.count < 0 ? "took" : "put", nameOf(c.item), count, c.count < 0 ? "out of" : "into", c.container, nameOfRef(ref),
              late ? " (it has only now loaded in our game)" : "");
    }
    return true;
}

// A weapon's or armour's own parts (OMOD records, sorted), when its stack has its own build.
std::vector<std::uint32_t> modsOf(RE::TESBoundObject* obj, RE::BGSInventoryItem::Stack* st) {
    std::vector<std::uint32_t> mods;
    if (!obj || !st || !st->extra) return mods;
    const auto type = obj->GetFormType();
    if (type != RE::ENUM_FORM_ID::kWEAP && type != RE::ENUM_FORM_ID::kARMO) return mods;
    if (auto* inst = st->extra->GetByType<RE::BGSObjectInstanceExtra>())
        for (const auto& m : inst->GetIndexData())
            if (!m.disabled && m.objectID && mods.size() < kMaxModsPerItem) mods.push_back(m.objectID);
    std::sort(mods.begin(), mods.end());
    return mods;
}

bool itemLess(const ContainerItem& a, const ContainerItem& b) {
    return a.item != b.item ? a.item < b.item : a.mods < b.mods;
}

// Everything a container holds, summed per item record (and per build, for weapons and
// armour with their own parts) and sorted by it. False when the game has built no item
// list for it (yet).
bool readContents(RE::TESObjectREFR* ref, std::vector<ContainerItem>& out, bool* unrolled = nullptr) {
    auto* inv = ref ? ref->inventoryList : nullptr;
    if (!inv) return false;
    if (unrolled) *unrolled = false;
    std::map<std::pair<std::uint32_t, std::vector<std::uint32_t>>, std::int32_t> sums;
    {
        RE::BSAutoReadLock lock(inv->rwLock);
        for (auto& item : inv->data) {
            if (!item.object) continue;
            // A list of "one of these at random" still in the box: the game has not rolled it yet.
            if (unrolled && item.object->Is(RE::ENUM_FORM_ID::kLVLI)) *unrolled = true;
            const auto id = item.object->GetFormID();
            if (id >= 0xFF000000u) continue;  // made while playing: another id in every game
            int stacks = 0;
            for (auto* st = item.stackData.get(); st && stacks < 4096; st = st->nextStack.get(), ++stacks)
                if (st->count > 0) sums[{id, modsOf(item.object, st)}] += static_cast<std::int32_t>(st->count);
        }
    }
    out.clear();
    for (auto& [key, n] : sums) {
        if (n <= 0) continue;
        if (out.size() >= kMaxContainerItems) break;
        out.push_back({key.first, n, key.second});
    }
    return true;
}

std::uint64_t hashOf(const std::vector<ContainerItem>& items) {
    std::uint64_t h = 1469598103934665603ull;
    const auto mix = [&h](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            h ^= (v >> (i * 8)) & 0xFFu;
            h *= 1099511628211ull;
        }
    };
    for (const auto& it : items) {
        mix(it.item);
        mix(static_cast<std::uint32_t>(it.count));
        mix(static_cast<std::uint32_t>(it.mods.size()));
        for (const auto m : it.mods) mix(m);
    }
    return h;
}

// Attaching parts to an item in an inventory needs three game functions the Address
// Library has to know (as for the stand-ins' weapons).
bool partsKnown() {
    static const bool known = [] {
        const auto write = RE::ID::BGSInventoryList::FindAndWriteStackDataForItem;
        const auto data = RE::ID::BGSInventoryItem::GetInstanceData;
        const auto table = RE::VTABLE::BGSInventoryItem__ModifyModDataFunctor[0];
        const bool ok = crash_log::knowsId(write.id()) && rtti::inGameImage(write.address()) && crash_log::knowsId(data.id()) &&
                        rtti::inGameImage(data.address()) && crash_log::knowsId(table.id()) && rtti::inGameImage(table.address());
        if (!ok)
            LOG_W(Sync, "containers: the Address Library lacks what attaching weapon parts needs; weapons and armour in "
                        "containers and bodies are matched by record only, not by their parts");
        return ok;
    }();
    return known;
}

// Where in an item's list of stacks the one stack without a build of its own is (the one
// just added), or -1.
int plainStackIndex(RE::TESObjectREFR* ref, const RE::TESBoundObject* obj) {
    auto* inv = ref->inventoryList;
    if (!inv) return -1;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data) {
        if (item.object != obj) continue;
        int i = 0;
        for (auto* st = item.stackData.get(); st && i < 4096; st = st->nextStack.get(), ++i)
            if (!st->extra || !st->extra->GetByType<RE::BGSObjectInstanceExtra>()) return i;
    }
    return -1;
}

// Gives the holder one of `obj` built with exactly these parts: a plain one is added, then
// each part is attached to that stack with the game's own "change the parts of this
// inventory item" step. How many parts went on.
int addBuilt(RE::TESObjectREFR* ref, RE::TESBoundObject* obj, const std::vector<std::uint32_t>& mods) {
    ref->AddObjectToContainer(obj, RE::BSTSmartPointer<RE::ExtraDataList>{}, 1, nullptr, RE::ITEM_REMOVE_REASON::kNone);
    const int index = plainStackIndex(ref, obj);
    if (index < 0) return 0;
    int attached = 0;
    for (const auto modId : mods) {
        auto* modForm = RE::TESForm::GetFormByID(modId);
        auto* mod = modForm ? modForm->As<RE::BGSMod::Attachment::Mod>() : nullptr;
        if (!mod) continue;
        bool ok = false;
        RE::BGSInventoryItem::CheckStackIDFunctor which(static_cast<std::uint32_t>(index));
        RE::BGSInventoryItem::ModifyModDataFunctor write(mod, 0, true, &ok);
        ref->FindAndWriteStackDataForInventoryItem(obj, which, write);
        if (ok) ++attached;
    }
    return attached;
}

// Per container and record: how many times its builds were made anew here. A build our
// game won't take would otherwise be made again at every word.
std::map<std::pair<std::uint32_t, std::uint32_t>, int> g_rebuilt;

// Our own changes of the last moments, by container (game thread).
void noteTouched(clock::time_point now) {
    std::vector<std::uint32_t> touched;
    {
        std::scoped_lock lock(g_mtx);
        touched.swap(g_touched);
    }
    for (const auto id : touched) {
        g_vendorWord.erase(id);
        g_touchedAt[id] = now;
        g_everTouched.insert(id);
    }
}

// What the containers around the players hold, told once and whenever it changes. The host
// tells all of them. A guest tells only those the host's own game has not spoken for after
// a few seconds: it has run off to where the host's game has nothing loaded, and until
// the host gets there, what the guest's game holds is all there is to go by.
void tellContents(clock::time_point now, bool bodiesOnly = false) {
    noteTouched(now);
    const bool host = g_host;
    int sent = 0, unread = 0;
    // The containers around the players, and the chests of the vendors around them.
    std::vector<RE::NiPointer<RE::TESObjectREFR>> boxes;
    if (!bodiesOnly) {
        boxes = objects::nearbyContainers(60.f);
        for (auto& chest : vendors::chestsNear(60.f)) boxes.push_back(std::move(chest));
    }
    for (const auto& r : boxes) {
        const auto id = r->GetFormID();
        if (g_truth.count(id)) continue;  // another game's word about it is still to be done here first
        if (!host) {
            if (g_heardHost.count(id)) continue;
            const auto seen = g_firstSeen.try_emplace(id, now).first;
            if (now - seen->second < std::chrono::seconds(8)) continue;  // the host's word may be on its way
        }
        std::vector<ContainerItem> items;
        bool unrolled = false;
        if (!readContents(r.get(), items, &unrolled) || unrolled) {
            ++unread;
            continue;
        }
        // Empty, although its record lists things, and nobody touched it this session: the
        // game may simply not have filled it yet. Saying "empty" would empty the guests'
        // boxes, so nothing is said until it holds something or someone used it.
        if (items.empty() && !g_everTouched.count(id)) {
            auto* base = r->GetObjectReference();
            const auto* box = base ? base->As<RE::TESObjectCONT>() : nullptr;
            if (box && box->numContainerObjects > 0) {
                if (g_told.emplace(id, 0).second) ++g_emptyUntold;  // counted once; 0 is never a real hash
                continue;
            }
        }
        const auto h = hashOf(items);
        const auto told = g_told.find(id);
        if (told != g_told.end() && told->second == h) continue;
        if (sent >= 16) continue;  // the others in the next second
        ++sent;
        ++g_toldCount;
        const bool again = told != g_told.end();
        g_told[id] = h;
        if (g_truthLogs < 400) {
            ++g_truthLogs;
            std::int32_t total = 0;
            for (const auto& it : items) total += it.count;
            LOG_I(Sync, "containers: {:08X} ({}) holds {} kinds of items, {} in all{}; telling the others{}", id,
                  nameOfRef(r.get()), items.size(), total, again ? " (it changed)" : "",
                  host ? "" : " (the host's game has not spoken for it; it counts where the host has nothing loaded)");
        }
        std::scoped_lock lock(g_mtx);
        if (g_outHolds.size() < 256) g_outHolds.push_back({id, std::move(items), kNoPlayer});
    }
    g_unread += static_cast<std::uint64_t>(unread);
    if (!host) {
        // Bodies where the host's game has nothing loaded (we went off alone and killed
        // something there): ours is all there is to go by, as for a box. Only bodies of the
        // world's own actors, and not one another game runs.
        if (bodiesOnly) return;
        for (const auto& r : objects::nearbyBodies(60.f)) {
            const auto id = r->GetFormID();
            if (id >= 0xFF000000u || g_truth.count(id) || g_heardHost.count(id) || npcs::mirrored(id)) continue;
            const auto seen = g_firstSeen.try_emplace(id, now).first;
            if (now - seen->second < std::chrono::seconds(8)) continue;
            std::vector<ContainerItem> items;
            if (!readContents(r.get(), items)) continue;
            const auto h = hashOf(items);
            const auto told = g_told.find(id);
            if (told != g_told.end() && told->second == h) continue;
            if (sent >= 16) continue;
            ++sent;
            ++g_guestBodiesTold;
            g_told[id] = h;
            if (g_truthLogs < 400) {
                ++g_truthLogs;
                LOG_I(Sync, "containers: the body {:08X} ({}) holds {} kinds of items; the host's game has not spoken for it, so "
                            "ours is told (it counts where the host has nothing loaded)",
                      id, nameOfRef(r.get()), items.size());
            }
            std::scoped_lock lock(g_mtx);
            if (g_outHolds.size() < 256) g_outHolds.push_back({id, std::move(items), kNoPlayer});
        }
        return;
    }
    // Bodies: told by the host only (its game runs every actor), 0.4 s after the death, and
    // again when what it holds changes (the gun it drops as it dies leaves it a moment
    // later). It was 2 s, plus up to a second until the next look: in the Dec 21 night test a
    // guest's fresh body held its own game's loot for 5 s (44 rounds where the host's had 10).
    for (const auto& r : objects::nearbyBodies(60.f)) {
        const auto id = r->GetFormID();
        const auto seen = g_bodySeen.try_emplace(id, now).first;
        if (now - seen->second < std::chrono::milliseconds(400)) continue;
        std::vector<ContainerItem> items;
        if (!readContents(r.get(), items)) continue;
        const auto h = hashOf(items);
        const auto told = g_told.find(id);
        if (told != g_told.end() && told->second == h) continue;
        if (sent >= 16) continue;
        ++sent;
        ++g_toldCount;
        ++g_bodiesTold;
        const bool again = told != g_told.end();
        g_told[id] = h;
        if (g_truthLogs < 400) {
            ++g_truthLogs;
            std::int32_t total = 0;
            for (const auto& it : items) total += it.count;
            LOG_I(Sync, "containers: the body {:08X} ({}) holds {} kinds of items, {} in all{}; telling the others", id,
                  nameOfRef(r.get()), items.size(), total, again ? " (it changed)" : "");
        }
        std::scoped_lock lock(g_mtx);
        if (g_outHolds.size() < 256) g_outHolds.push_back({id, std::move(items), kNoPlayer});
    }
}

// Changes heard while a container wasn't loaded here, no longer needed.
// The kinds of things a living actor's loot is made of: ammo, caps and junk, chems and food,
// keys, notes and holotapes.
bool lootKind(std::uint32_t item) {
    auto* f = RE::TESForm::GetFormByID(item);
    if (!f) return false;
    const auto t = f->GetFormType();
    return t == RE::ENUM_FORM_ID::kAMMO || t == RE::ENUM_FORM_ID::kMISC || t == RE::ENUM_FORM_ID::kALCH ||
           t == RE::ENUM_FORM_ID::kKEYM || t == RE::ENUM_FORM_ID::kBOOK || t == RE::ENUM_FORM_ID::kNOTE;
}

bool readLoot(RE::TESObjectREFR* ref, std::vector<ContainerItem>& out) {
    std::vector<ContainerItem> all;
    bool unrolled = false;
    if (!readContents(ref, all, &unrolled) || unrolled) return false;
    // Summed per record: how a stack is built does not matter for these kinds.
    std::map<std::uint32_t, std::int32_t> sums;
    for (const auto& it : all)
        if (it.count > 0 && lootKind(it.item)) sums[it.item] += it.count;
    out.clear();
    for (const auto& [item, n] : sums) out.push_back({item, n, {}});
    return true;
}

// Host: what the living actors around the players carry, told once each and when it changes.
void tellLoot() {
    if (!g_npcLoot) return;
    const auto companions = npcs::hostCompanions();
    int sent = 0;
    for (const auto& r : objects::nearbyLiving(60.f)) {
        if (sent >= 8) break;  // the others in the next second
        const auto id = r->GetFormID();
        if (std::find(companions.begin(), companions.end(), id) != companions.end()) continue;  // what a companion carries is its player's
        std::vector<ContainerItem> items;
        if (!readLoot(r.get(), items)) continue;
        const auto h = hashOf(items);
        const auto told = g_toldLoot.find(id);
        if (told != g_toldLoot.end() && told->second == h) continue;
        if (g_toldLoot.size() > 8000) g_toldLoot.clear();
        g_toldLoot[id] = h;
        ++sent;
        ++g_lootTold;
        std::scoped_lock lock(g_mtx);
        if (g_outLoot.size() < 256) g_outLoot.push_back({id, std::move(items)});
    }
}

// Guest: our living copy carries what the host's does. True when there is nothing left to do.
bool equalLoot(std::uint32_t ourId, const std::vector<ContainerItem>& theirs) {
    auto* form = RE::TESForm::GetFormByID(ourId);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!actor) return true;
    if (actor->lifeState == 1 || actor->lifeState == 2) return true;  // a body: the host tells what it holds
    if (!here(actor)) return false;
    std::vector<ContainerItem> ours;
    if (!readLoot(actor, ours)) return false;
    std::map<std::uint32_t, std::pair<std::int32_t, std::int32_t>> diff;  // record -> (theirs, ours)
    for (const auto& it : theirs)
        if (lootKind(it.item)) diff[it.item].first += it.count;
    for (const auto& it : ours) diff[it.item].second += it.count;
    const auto target = consoleId(ourId);
    int calls = 0, added = 0, removed = 0;
    std::string what;
    for (const auto& [item, sides] : diff) {
        const std::int32_t d = sides.first - sides.second;
        if (d == 0) continue;
        if (calls >= 40) return false;  // the rest at the next look
        ++calls;
        intro_skip::runConsole(std::format("{}.{} {:08X} {}", target, d > 0 ? "additem" : "removeitem", item, d > 0 ? d : -d));
        (d > 0 ? added : removed) += d > 0 ? d : -d;
        if (calls <= 6) what += std::format("{}{}{} {}", what.empty() ? "" : ", ", d > 0 ? "+" : "-", d > 0 ? d : -d, nameOf(item));
    }
    if (!calls) {
        ++g_lootSame;
        return true;
    }
    ++g_lootFixed;
    if (g_lootLogs < 200) {
        ++g_lootLogs;
        LOG_I(Sync, "containers: {:08X} ({}) is alive and now carries what the host's carries: {} items added, {} taken away ({}{})",
              ourId, nameOfRef(actor), added, removed, what, calls > 6 ? ", ..." : "");
    }
    return true;
}

void dropWaiting(std::uint32_t container) {
    const auto w = g_waiting.find(container);
    if (w == g_waiting.end()) return;
    g_waitingCount -= (std::min)(g_waitingCount, w->second.size());
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "containers: {:08X} now holds what the other game says; the {} changes kept for it are in that already",
              container, w->second.size());
    }
    g_waiting.erase(w);
}

// Makes our own container hold what another game's holds: on a guest the host's, or
// another guest's where the host has nothing loaded; on the host a guest's, for a
// container the host's game has only now loaded. False when that has to wait (not loaded
// here, we just changed it ourselves, or more to do than fits one go).
bool makeEqual(const ContainerContents& c, clock::time_point now) {
    if (const auto t = g_touchedAt.find(c.container); t != g_touchedAt.end() && now - t->second < std::chrono::seconds(3))
        return false;  // our own take is on its way to the host; its answer comes as a newer word
    auto* form = RE::TESForm::GetFormByID(c.container);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!here(ref)) return false;
    // A body: only once that actor is dead in our game too (else its gear would be taken
    // off a living one).
    auto* actor = ref->As<RE::Actor>();
    if (actor && actor->lifeState != 1 && actor->lifeState != 2) return false;
    const auto target = consoleId(c.container);
    std::vector<ContainerItem> ours;
    if (!readContents(ref, ours)) {
        if (actor) {
            LOG_W(Sync, "containers: {:08X} ({}) is dead here but our game has no item list for it; left as it is",
                  c.container, nameOfRef(ref));
            return true;
        }
        // The game has built no item list for it. A few looks later it is emptied and
        // filled by hand (the console calls make the list).
        if (++g_noList[c.container] < 3) return false;
        g_noList.erase(c.container);
        intro_skip::runConsole(std::format("{}.removeallitems", target));
        ++g_activity;
        int kinds = 0;
        for (const auto& it : c.items) {
            if (it.count <= 0 || kinds >= 80) continue;
            intro_skip::runConsole(std::format("{}.additem {:08X} {}", target, it.item, it.count));
            ++kinds;
        }
        ++g_truthFixed;
        LOG_I(Sync, "containers: {:08X} ({}) had no item list in our game; emptied and filled with player {}'s {} kinds of items",
              c.container, nameOfRef(ref), static_cast<int>(c.from), c.items.size());
        g_told[c.container] = hashOf(c.items);
        dropWaiting(c.container);
        return true;
    }
    // By record, then by build: the same record with other parts counts as another item.
    using Builds = std::map<std::vector<std::uint32_t>, std::int32_t>;
    std::map<std::uint32_t, std::pair<Builds, Builds>> diff;  // record -> (theirs, ours)
    for (const auto& it : c.items)
        if (it.count > 0) diff[it.item].first[it.mods] += it.count;
    for (const auto& it : ours)
        if (it.count > 0) diff[it.item].second[it.mods] += it.count;
    int calls = 0, added = 0, removed = 0, rebuilt = 0;
    bool more = false;
    std::string what;
    const auto total = [](const Builds& b) {
        std::int32_t n = 0;
        for (const auto& [m, k] : b) n += k;
        return n;
    };
    const auto anyBuild = [](const Builds& b) {
        return std::any_of(b.begin(), b.end(), [](const auto& e) { return !e.first.empty(); });
    };
    for (const auto& [item, sides] : diff) {
        const auto& [theirs, mine] = sides;
        if (theirs == mine) continue;
        // A "one of these at random" list our game has not rolled yet is left alone.
        auto* f = RE::TESForm::GetFormByID(item);
        if (!f || f->Is(RE::ENUM_FORM_ID::kLVLI)) continue;
        if (calls >= 80) {
            more = true;  // the rest at the next look
            break;
        }
        const std::int32_t want = total(theirs), have = total(mine);
        auto* obj = f->As<RE::TESBoundObject>();
        auto& tries = g_rebuilt[{c.container, item}];
        // Built differently (a pipe pistol here, a pipe rifle there): ours of that record
        // are taken away and theirs are made, part by part.
        if ((anyBuild(theirs) || anyBuild(mine)) && obj && tries < 2 && partsKnown()) {
            ++tries;
            ++rebuilt;
            if (have > 0) {
                intro_skip::runConsole(std::format("{}.removeitem {:08X} {}", target, item, have));
                ++calls;
            }
            int made = 0, parts = 0, partsWanted = 0;
            for (const auto& [mods, n] : theirs) {
                if (mods.empty()) continue;
                for (std::int32_t k = 0; k < n && made < 20; ++k, ++made) {
                    parts += addBuilt(ref, obj, mods);
                    partsWanted += static_cast<int>(mods.size());
                    ++calls;
                }
            }
            if (const auto plain = theirs.find(std::vector<std::uint32_t>{}); plain != theirs.end() && plain->second > 0) {
                intro_skip::runConsole(std::format("{}.additem {:08X} {}", target, item, plain->second));
                ++calls;
            }
            removed += have;
            added += want;
            if (g_truthLogs < 400) {
                ++g_truthLogs;
                LOG_I(Sync, "containers: {:08X} ({}): {} {} built differently here; ours ({}) taken away, theirs ({}) made with "
                            "{} of {} parts attached",
                      c.container, nameOfRef(ref), nameOf(item), want == 1 ? "is" : "are", have, want, parts, partsWanted);
            }
            continue;
        }
        const std::int32_t d = want - have;
        if (d == 0) continue;
        ++calls;
        intro_skip::runConsole(std::format("{}.{} {:08X} {}", target, d > 0 ? "additem" : "removeitem", item, d > 0 ? d : -d));
        (d > 0 ? added : removed) += d > 0 ? d : -d;
        if (calls <= 8) what += std::format("{}{}{} {}", what.empty() ? "" : ", ", d > 0 ? "+" : "-", d > 0 ? d : -d, nameOf(item));
    }
    if (rebuilt > 0) what += std::format("{}{} records rebuilt with their parts", what.empty() ? "" : ", ", rebuilt);
    // What we hold now is what they said: nothing to say back about it (a guest), and
    // for the host the next look tells everyone, as its own word.
    if (!more && !g_host) g_told[c.container] = hashOf(c.items);
    // Changes kept for when it loaded are in that word already: done twice they'd be wrong.
    if (!more) dropWaiting(c.container);
    if (calls == 0) {
        ++g_truthSame;
        return true;
    }
    ++g_truthFixed;
    ++g_activity;
    if (g_truthLogs < 400) {
        ++g_truthLogs;
        LOG_I(Sync, "containers: {:08X} ({}) now holds what {} holds: {} items added, {} taken away ({}{}){}", c.container,
              nameOfRef(ref), c.from == sessionHost() ? std::string("the host's") : std::format("player {}'s", static_cast<int>(c.from)),
              added, removed, what, calls > 8 ? ", ..." : "", more ? "; more at the next look" : "");
    }
    return !more;
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncContainers;
    g_truthOn = s.containerTruth;
    g_npcLoot = s.npcLoot;
}

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "containers: sync_containers 0; what players take from containers is not shared");
        return;
    }
    const auto id = RE::ID::TESContainerChangedEvent::GetEventSource;
    if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
        LOG_W(Sync, "containers: the Address Library has no container event (id {}); containers are NOT shared", id.id());
        g_on = false;
        return;
    }
    auto* source = RE::TESContainerChangedEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "containers: the game gave no container event source; containers are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "containers: watching what our character takes out of and puts into containers (sync_containers = 1)");
}

std::vector<ContainerChange> take() {
    g_active = true;
    std::vector<ContainerChange> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    g_sent += out.size();
    return out;
}

void apply(const ContainerChange& in) {
    if (!g_on || !in.container || !in.item || !in.count) return;
    ++g_got;
    // The host's id of a body its game created while playing: ours of it.
    ContainerChange c = in;
    if (c.container >= 0xFF000000u) {
        c.container = npcs::ourIdOf(in.container, g_host);
        if (!c.container) {
            ++g_bodiesUnknown;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "containers: player {} {} {} x{} the host's {:08X}, which is no actor of ours; nothing done here",
                      static_cast<int>(in.player), in.count < 0 ? "took" : "put", nameOf(in.item),
                      in.count < 0 ? -in.count : in.count, in.container);
            }
            return;
        }
    }
    g_everTouched.insert(c.container);
    if (doNow(c, false)) return;
    // Not loaded here. If another game's word about it is kept, that word changes with it.
    if (const auto kept = g_truth.find(c.container); kept != g_truth.end()) {
        auto& items = kept->second.items;
        auto it = std::find_if(items.begin(), items.end(), [&](const ContainerItem& i) { return i.item == c.item; });
        if (it != items.end()) it->count = (std::max)(0, it->count + c.count);
        else if (c.count > 0) items.push_back({c.item, c.count});
        std::erase_if(items, [](const ContainerItem& i) { return i.count <= 0; });
        std::sort(items.begin(), items.end(), itemLess);
    }
    if (g_waitingCount >= 8000) return;
    g_waiting[c.container].push_back(c);
    ++g_waitingCount;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "containers: {:08X} isn't loaded in our game; {} x{} of {} is kept for when it is", c.container,
              c.count < 0 ? "taking out" : "putting in", c.count < 0 ? -c.count : c.count, nameOf(c.item));
    }
}

void setHost(bool host) { g_host = host; }

bool sums(std::uint32_t container, std::map<std::uint32_t, std::int32_t>& out) {
    out.clear();
    auto* form = RE::TESForm::GetFormByID(container);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted() || !ref->Get3D()) return false;
    std::vector<ContainerItem> items;
    if (!readContents(ref, items)) return false;
    for (const auto& it : items) out[it.item] += it.count;
    return true;
}

void reportOwn(std::uint32_t container, std::uint32_t item, std::int32_t count) {
    if (!g_on || !g_active || !container || container >= 0xFF000000u || !item || !count) return;
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 512) g_out.push_back({kNoPlayer, container, item, count});
    if (g_touched.size() < 512) g_touched.push_back(container);
}

std::uint64_t activity() { return g_activity.load(std::memory_order_relaxed); }

std::vector<ContainerContents> takeContents() {
    std::vector<ContainerContents> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_outHolds);
    return out;
}

std::vector<NpcLoot> takeLoot() {
    std::vector<NpcLoot> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_outLoot);
    return out;
}

void applyLoot(const NpcLoot& in) {
    if (!g_on || !g_truthOn || !g_npcLoot || !in.actor || g_host) return;
    ++g_lootGot;
    // An actor the host's game created while playing has another id here: ours of it.
    const std::uint32_t ours = in.actor >= 0xFF000000u ? npcs::ourIdOf(in.actor, false) : in.actor;
    if (!ours) return;
    if (g_lootWord.size() < 2000 || g_lootWord.count(ours)) g_lootWord[ours] = in.items;
}

void applyContents(const ContainerContents& in) {
    if (!g_on || !g_truthOn || !in.container) return;
    ++g_truthGot;
    // The host's id of a body its game created while playing: ours of it.
    ContainerContents c = in;
    if (c.container >= 0xFF000000u) {
        c.container = npcs::ourIdOf(in.container, g_host);
        if (!c.container) {
            ++g_bodiesUnknown;
            return;
        }
    }
    g_everTouched.insert(c.container);  // someone has been at it: an empty reading is real from now on
    const auto now = clock::now();
    noteTouched(now);
    if (g_host) {
        // A guest's word. Where our own game has the container loaded, ours counts and the
        // guest hears it from us. Where it hasn't (the guest ran off), theirs is kept: we
        // make our container hold it when we get there, and pass it on to who joins.
        auto* form = RE::TESForm::GetFormByID(c.container);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        bool ours = ref && ref->Get3D() && !ref->IsDeleted();
        if (!ours && ref && vendors::isChest(c.container)) {
            // A vendor's chest is never loaded: ours counts once our game has filled it.
            std::vector<ContainerItem> items;
            bool unrolled = false;
            ours = readContents(ref, items, &unrolled) && !unrolled && !items.empty();
        }
        if (ours) {
            ++g_wordIgnored;
            return;
        }
        const bool first = !g_truth.count(c.container);
        if (!first || g_truth.size() < 8000) g_truth[c.container] = c;
        ++g_wordKept;
        if (first && g_truthLogs < 400) {
            ++g_truthLogs;
            LOG_I(Sync, "containers: player {} is at {:08X}, which our game has not loaded; what it holds there ({} kinds of "
                        "items) is kept, and ours will hold the same when we get there",
                  static_cast<int>(c.from), c.container, c.items.size());
        }
        return;
    }
    if (c.from == sessionHost()) {
        g_heardHost.insert(c.container);
        if (vendors::isChest(c.container) && (g_vendorWord.size() < 400 || g_vendorWord.count(c.container)))
            g_vendorWord[c.container] = c;
    } else if (g_heardHost.count(c.container)) return;  // the host's own game has it: another guest's word doesn't count
    if (makeEqual(c, now)) {
        g_truth.erase(c.container);
    } else if (g_truth.size() < 8000 || g_truth.count(c.container)) {
        g_truth[c.container] = c;
        auto* form = RE::TESForm::GetFormByID(c.container);
        if (form && form->As<RE::Actor>()) g_bodyFastUntil = now + std::chrono::seconds(4);
    }
}

void noteDeath(std::uint32_t id) {
    if (!g_on || !g_truthOn || !g_host) return;
    const auto now = clock::now();
    g_bodySeen.try_emplace(id, now);
    g_bodyFastUntil = now + std::chrono::seconds(6);
}

void playerJoined() {
    if (!g_told.empty() || !g_truth.empty())
        LOG_I(Sync, "containers: a player joined; what the {} containers around us hold is told again, and what guests said about "
                    "{} we have not loaded is passed on",
              g_told.size(), g_truth.size());
    g_told.clear();
    g_toldLoot.clear();
    if (!g_host) return;
    std::scoped_lock lock(g_mtx);
    for (const auto& [id, c] : g_truth)
        if (g_outHolds.size() < 2000) g_outHolds.push_back(c);  // keeps whose word it was
}

void catchUp(int player) {
    if (!g_on || !g_truthOn || !g_host) return;
    LOG_I(Sync, "containers: player {} is past a loading screen; the {} containers around the players are told again now and in 5 s",
          player, g_told.size());
    g_told.clear();
    g_retellAt = clock::now() + std::chrono::seconds(5);
    std::scoped_lock lock(g_mtx);
    for (const auto& [id, c] : g_truth)
        if (g_outHolds.size() < 2000) g_outHolds.push_back(c);  // guests' words about what we have not loaded
}

void onFrame() {
    if (!g_on || !g_active) return;
    const auto now = clock::now();
    if (g_retellAt != clock::time_point{} && now >= g_retellAt) {
        g_retellAt = {};
        g_told.clear();  // the second round, for a guest whose character has only now arrived
    }
    // Once a second, what the containers around the players hold.
    // Our own moves with a holder the game created while playing: the host's id of it, if
    // it is an actor npcs knows (a body); anything else has no id the others know.
    {
        std::vector<ContainerChange> made;
        {
            std::scoped_lock lock(g_mtx);
            made.swap(g_outMade);
        }
        for (auto c : made) {
            auto* form = RE::TESForm::GetFormByID(c.container);
            const auto hostId = form && form->As<RE::Actor>() ? npcs::hostIdOf(c.container, g_host) : 0u;
            if (!hostId) {
                ++g_skippedTemp;
                continue;
            }
            c.container = hostId;
            std::scoped_lock lock(g_mtx);
            if (g_out.size() < 512) g_out.push_back(c);
        }
    }
    if (g_truthOn && now - g_scanAt > std::chrono::seconds(1)) {
        g_scanAt = now;
        g_bodyScanAt = now;
        tellContents(now);
        if (g_host) tellLoot();
    } else if (g_truthOn && g_host && now < g_bodyFastUntil && now - g_bodyScanAt > std::chrono::milliseconds(200)) {
        g_bodyScanAt = now;
        tellContents(now, true);
    }
    // Another game's words are gone through every 2 s; five times a second while one about a
    // body waits for our copy to die.
    if (now - g_lookAt < (now < g_bodyFastUntil && !g_host ? std::chrono::milliseconds(200) : std::chrono::milliseconds(2000)))
        return;
    g_lookAt = now;
    noteTouched(now);
    for (auto it = g_waiting.begin(); it != g_waiting.end();) {
        auto* form = RE::TESForm::GetFormByID(it->first);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (!here(ref)) {  // not loaded here yet
            ++it;
            continue;
        }
        for (const auto& c : it->second) doNow(c, true);
        g_waitingCount -= (std::min)(g_waitingCount, it->second.size());
        it = g_waiting.erase(it);
    }
    // What the host's living actors carry: ours carry the same.
    {
        int done = 0;
        for (auto it = g_lootWord.begin(); it != g_lootWord.end() && done < 6;) {
            auto* form = RE::TESForm::GetFormByID(it->first);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            if (!here(ref)) {  // not loaded here: stays kept
                ++it;
                continue;
            }
            ++done;
            it = equalLoot(it->first, it->second) ? g_lootWord.erase(it) : std::next(it);
        }
    }
    // Another game's word about containers that were not loaded here, or were busy.
    {
        int done = 0;
        for (auto it = g_truth.begin(); it != g_truth.end() && done < 6;) {
            auto* form = RE::TESForm::GetFormByID(it->first);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            if (!here(ref)) {  // not loaded here: stays kept
                ++it;
                continue;
            }
            ++done;
            it = makeEqual(it->second, now) ? g_truth.erase(it) : std::next(it);
        }
    }
    // Guest: a vendor's chest that no longer holds what the host last said, although nothing
    // was bought or sold here since: our game restocked it by its own clock. Back to the host's.
    if (!g_host && g_truthOn && now - g_vendorCheckAt > std::chrono::seconds(5)) {
        g_vendorCheckAt = now;
        for (const auto& [id, word] : g_vendorWord) {
            if (g_truth.count(id) || g_vendorDrifts[id] >= 20) continue;
            if (const auto t = g_touchedAt.find(id); t != g_touchedAt.end() && now - t->second < std::chrono::seconds(5)) continue;
            auto* form = RE::TESForm::GetFormByID(id);
            auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
            std::vector<ContainerItem> ours;
            if (!here(ref) || !readContents(ref, ours) || hashOf(ours) == hashOf(word.items)) continue;
            ++g_vendorDrifts[id];
            g_truth[id] = word;
            LOG_I(Sync, "containers: the vendor chest {:08X} ({}) no longer holds what the host last said ({} kinds of items "
                        "here, {} there) and nobody traded here; made the same as the host's again",
                  id, nameOfRef(ref), ours.size(), word.items.size());
        }
    }
    if (now - g_summaryAt > std::chrono::seconds(30)) {
        g_summaryAt = now;
        if (g_lootTold || g_lootGot || g_guestBodiesTold)
            LOG_D(Sync, "containers: living actors' loot: {} told, {} heard, {} of ours carried the same already, {} made equal, {} "
                        "still waiting for our copy; {} bodies told where the host has nothing loaded",
                  g_lootTold, g_lootGot, g_lootSame, g_lootFixed, g_lootWord.size(), g_guestBodiesTold);
        LOG_D(Sync, "containers: so far {} moves between us and a container seen ({} sent, {} skipped because the holder was "
                    "created while playing, {} left out as a power armor suit going on or off); {} heard from others, {} done here ({} of them after the container loaded), {} "
                    "waiting for {} containers to load. The host's word: {} told by us ({} of them bodies; {} looks found no rolled item list, {} empty untouched ones not told), "
                    "{} heard, {} already the same, {} made the same, {} waiting; as the host {} guests' words kept, {} not needed; "
                    "{} words about a body we have no actor for",
              g_seen.load(), g_sent.load(), g_skippedTemp.load(), g_skippedSuit.load(), g_got, g_applied, g_late, g_waitingCount, g_waiting.size(),
              g_toldCount, g_bodiesTold, g_unread, g_emptyUntold, g_truthGot, g_truthSame, g_truthFixed, g_truth.size(), g_wordKept,
              g_wordIgnored, g_bodiesUnknown);
    }
}

void clear() {  // game thread (posted by the session when it ends)
    g_active = false;
    g_host = false;
    g_waiting.clear();
    g_waitingCount = 0;
    g_told.clear();
    g_retellAt = {};
    g_truth.clear();
    g_touchedAt.clear();
    g_noList.clear();
    g_everTouched.clear();
    g_heardHost.clear();
    g_firstSeen.clear();
    g_bodySeen.clear();
    g_vendorWord.clear();
    g_vendorDrifts.clear();
    g_bodyFastUntil = g_bodyScanAt = {};
    g_toldLoot.clear();
    g_lootWord.clear();
    std::scoped_lock lock(g_mtx);
    g_outLoot.clear();
    g_out.clear();
    g_outMade.clear();
    g_outHolds.clear();
    g_touched.clear();
}

std::vector<std::uint32_t> partsOf(RE::TESBoundObject* obj, RE::BGSInventoryItem::Stack* st) { return modsOf(obj, st); }

int addWithParts(RE::TESObjectREFR* ref, RE::TESBoundObject* obj, const std::vector<std::uint32_t>& mods) {
    if (!ref || !obj || !partsKnown()) return -1;
    return addBuilt(ref, obj, mods);
}

}  // namespace wp::plugin::containers
