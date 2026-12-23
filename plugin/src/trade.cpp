#include "trade.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#include <imgui.h>

#include "containers.h"
#include "diag.h"
#include "intro_skip.h"
#include "overlay.h"
#include "puppets.h"
#include "rewards.h"
#include "ui_theme.h"

namespace wp::plugin::trade {
namespace {

using clock = std::chrono::steady_clock;
constexpr float         kUnitsPerMeter = 70.f;
constexpr std::uint32_t kPipBoy = 0x00021B3B;
constexpr auto          kAskFor = std::chrono::seconds(30);

enum class Phase { None, Asking, Asked, Open };

struct Row {
    ContainerItem item;   // count: how many we carry (ours) or are offered (theirs)
    std::string   name;
    std::int32_t  offered = 0;  // ours only: how many are on the table
};

std::atomic<bool>  g_on = true;
std::atomic<int>   g_key = 0x4A;
std::atomic<float> g_range = 5.f;

std::mutex         g_mtx;      // everything below
Phase              g_phase = Phase::None;
PlayerId           g_partner = kNoPlayer;
clock::time_point  g_phaseAt{};
std::vector<Row>   g_mine;
std::vector<Row>   g_theirs;
std::uint16_t      g_myRev = 0, g_theirRev = 0;
bool               g_weReady = false, g_theyReady = false;
std::vector<Trade> g_out;
std::string        g_note;      // a line under the banner or in the window
clock::time_point  g_noteUntil{};
bool               g_wantOverlay = false;   // the window asked for the cursor
clock::time_point  g_overlayAt{};
std::unordered_map<PlayerId, std::string> g_names;
PlayerId           g_askRequest = kNoPlayer;  // from the Co-op window's TRADE button

// Game thread only.
bool              g_keyWas = false;
clock::time_point g_nextRead{};

std::string nameOfPlayer(PlayerId id) {  // g_mtx held
    const auto it = g_names.find(id);
    return it != g_names.end() && !it->second.empty() ? it->second : std::format("Player {}", static_cast<int>(id));
}

void say(std::string text, int seconds = 6) {  // g_mtx held
    g_note = std::move(text);
    g_noteUntil = clock::now() + std::chrono::seconds(seconds);
}

void push(TradeStep step, std::vector<ContainerItem> items = {}) {  // g_mtx held
    Trade t;
    t.to = g_partner;
    t.step = step;
    t.revision = g_myRev;
    t.seen = g_theirRev;
    t.items = std::move(items);
    if (g_out.size() < 64) g_out.push_back(std::move(t));
}

void reset() {  // g_mtx held
    g_phase = Phase::None;
    g_partner = kNoPlayer;
    g_mine.clear();
    g_theirs.clear();
    g_myRev = g_theirRev = 0;
    g_weReady = g_theyReady = false;
    if (g_wantOverlay) {
        g_wantOverlay = false;
        overlay::setOpen(false);
    }
}

std::vector<ContainerItem> offerOf(const std::vector<Row>& rows) {
    std::vector<ContainerItem> out;
    for (const auto& r : rows)
        if (r.offered > 0 && out.size() < kMaxTradeItems) out.push_back({r.item.item, r.offered, r.item.mods});
    return out;
}

// Our offer changed: told to the other, and nobody is ready anymore.
void sendOffer() {  // g_mtx held
    ++g_myRev;
    g_weReady = g_theyReady = false;
    push(TradeStep::Offer, offerOf(g_mine));
}

std::string itemName(std::uint32_t id, const std::vector<std::uint32_t>& mods) {
    auto* form = RE::TESForm::GetFormByID(id);
    const auto full = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    std::string name = full.empty() ? std::format("{:08X}", id) : std::string(full);
    if (!mods.empty()) name += std::format("  [{} part{}]", mods.size(), mods.size() == 1 ? "" : "s");
    return name;
}

bool tradeable(RE::TESBoundObject* obj) {
    const auto id = obj->GetFormID();
    if (id >= 0xFF000000u || id == kPipBoy) return false;
    switch (obj->GetFormType()) {
        case RE::ENUM_FORM_ID::kWEAP:
        case RE::ENUM_FORM_ID::kARMO:
        case RE::ENUM_FORM_ID::kALCH:
        case RE::ENUM_FORM_ID::kAMMO:
        case RE::ENUM_FORM_ID::kMISC:
        case RE::ENUM_FORM_ID::kBOOK: break;
        default: return false;
    }
    return !RE::TESFullName::GetFullName(*obj).empty();
}

// What our character carries and could hand over: summed per record and build, without
// what it wears or holds. Game thread.
std::vector<Row> readOurs(RE::PlayerCharacter* player) {
    std::vector<Row> rows;
    auto* inv = player ? player->inventoryList : nullptr;
    if (!inv) return rows;
    std::map<std::pair<std::uint32_t, std::vector<std::uint32_t>>, std::int32_t> sums;
    {
        RE::BSAutoReadLock lock(inv->rwLock);
        for (auto& item : inv->data) {
            if (!item.object || !tradeable(item.object)) continue;
            int stacks = 0;
            for (auto* st = item.stackData.get(); st && stacks < 4096; st = st->nextStack.get(), ++stacks)
                if (st->count > 0 && !st->IsEquipped())
                    sums[{item.object->GetFormID(), containers::partsOf(item.object, st)}] += static_cast<std::int32_t>(st->count);
        }
    }
    for (auto& [key, n] : sums) {
        if (n <= 0) continue;
        Row r;
        r.item = {key.first, n, key.second};
        r.name = itemName(key.first, key.second);
        rows.push_back(std::move(r));
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.name < b.name; });
    return rows;
}

// Takes `it.count` of exactly this build out of our character's inventory. How many went.
std::int32_t takeFromPlayer(RE::PlayerCharacter* player, const ContainerItem& it) {
    auto* form = RE::TESForm::GetFormByID(it.item);
    auto* obj = form ? form->As<RE::TESBoundObject>() : nullptr;
    auto* inv = player->inventoryList;
    if (!obj || !inv || it.count <= 0) return 0;
    // Which stacks hold this build (not worn), and is there any other build of the record?
    std::vector<std::pair<std::uint32_t, std::int32_t>> plan;  // stack index, how many
    bool otherBuilds = false;
    std::int32_t left = it.count;
    {
        RE::BSAutoReadLock lock(inv->rwLock);
        for (auto& item : inv->data) {
            if (item.object != obj) continue;
            std::uint32_t index = 0;
            for (auto* st = item.stackData.get(); st && index < 4096; st = st->nextStack.get(), ++index) {
                if (st->count == 0) continue;
                if (st->IsEquipped() || containers::partsOf(obj, st) != it.mods) {
                    otherBuilds = true;
                    continue;
                }
                if (left <= 0) continue;
                const auto n = (std::min)(left, static_cast<std::int32_t>(st->count));
                plan.emplace_back(index, n);
                left -= n;
            }
        }
    }
    const std::int32_t found = it.count - left;
    if (found <= 0) return 0;
    if (!otherBuilds) {
        // Only this build of it in the inventory: the plain console way, as everywhere else.
        intro_skip::runConsole(std::format("player.removeitem {:08X} {}", it.item, found));
        return found;
    }
    // Other builds of the same record are carried too (or one is worn): each stack is named,
    // last first, so taking one whole stack doesn't renumber the ones still to do.
    std::sort(plan.begin(), plan.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [index, n] : plan) {
        RE::TESObjectREFR::RemoveItemData data(obj, n);
        data.stackData.push_back(index);
        data.reason = RE::ITEM_REMOVE_REASON::kNone;
        player->RemoveItem(data);
    }
    return found;
}

// Gives our character `it.count` of this build.
void giveToPlayer(RE::PlayerCharacter* player, const ContainerItem& it) {
    if (it.count <= 0) return;
    auto* form = RE::TESForm::GetFormByID(it.item);
    auto* obj = form ? form->As<RE::TESBoundObject>() : nullptr;
    if (!obj) {
        LOG_W(Sync, "trade: {:08X} is no item in our game (another load order?); not received", it.item);
        return;
    }
    if (it.mods.empty()) {
        intro_skip::runConsole(std::format("player.additem {:08X} {}", it.item, it.count));
        return;
    }
    int parts = 0, made = 0;
    for (std::int32_t k = 0; k < it.count && k < 50; ++k) {
        rewards::ours(it.item, 1);  // no reward of the game's
        const int got = containers::addWithParts(player, obj, it.mods);
        if (got < 0) {
            // The game functions for parts are unknown here: the plain item, so nothing is lost outright.
            intro_skip::runConsole(std::format("player.additem {:08X} {}", it.item, it.count - k));
            LOG_W(Sync, "trade: {} received without its {} parts (the Address Library lacks what attaching them needs)",
                  itemName(it.item, {}), it.mods.size());
            return;
        }
        parts += got;
        ++made;
    }
    LOG_I(Sync, "trade: {} x{} built here with {} of {} parts", itemName(it.item, {}), made, parts,
          made * static_cast<int>(it.mods.size()));
}

std::string listText(const std::vector<ContainerItem>& items) {
    if (items.empty()) return "nothing";
    std::string s;
    int shown = 0;
    for (const auto& it : items) {
        if (shown++ >= 6) {
            s += std::format(", and {} more", items.size() - 6);
            break;
        }
        if (!s.empty()) s += ", ";
        s += std::format("{} x{}", itemName(it.item, it.mods), it.count);
    }
    return s;
}

// How far the other player's stand-in is, in meters; below zero when it isn't here.
float metersTo(RE::PlayerCharacter* player, PlayerId who, PlayerId* nearest = nullptr) {
    float best = -1.f;
    for (const auto& [owner, actor] : Puppets::get().bodies()) {
        if (!actor || (who != kNoPlayer && owner != who)) continue;
        const auto d = actor->data.location - player->data.location;
        const float m = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z) / kUnitsPerMeter;
        if (best < 0.f || m < best) {
            best = m;
            if (nearest) *nearest = owner;
        }
    }
    return best;
}

// We want a trade with `who` (the key near them, or the Co-op window's button). Game thread.
void startAsk(RE::PlayerCharacter* player, PlayerId who) {
    PlayerId target = who;
    const float meters = metersTo(player, who, &target);
    const float range = g_range.load();
    std::scoped_lock lock(g_mtx);
    if (g_phase != Phase::None) return;
    if (meters < 0.f || target == kNoPlayer) {
        say(who == kNoPlayer ? "No other player is near enough to trade with." : nameOfPlayer(who) + " is not here.");
        return;
    }
    if (range > 0.f && meters > range) {
        say(std::format("{} is too far away to trade ({:.0f} m; come within {:.0f} m).", nameOfPlayer(target), meters, range));
        return;
    }
    g_partner = target;
    g_phase = Phase::Asking;
    g_phaseAt = clock::now();
    push(TradeStep::Ask);
    LOG_I(Sync, "trade: asked player {} ('{}', {:.1f} m away) to trade", static_cast<int>(target), nameOfPlayer(target), meters);
}

void openWindow() {  // g_mtx held, game thread
    g_phase = Phase::Open;
    g_phaseAt = clock::now();
    g_myRev = g_theirRev = 0;
    g_weReady = g_theyReady = false;
    g_theirs.clear();
    g_mine = readOurs(RE::PlayerCharacter::GetSingleton());
    g_nextRead = clock::now() + std::chrono::milliseconds(500);
    g_wantOverlay = true;
    g_overlayAt = clock::now();
    overlay::setOpen(true);
    LOG_I(Sync, "trade: window open with player {} ('{}'); we carry {} kinds of items that can be traded",
          static_cast<int>(g_partner), nameOfPlayer(g_partner), g_mine.size());
}

bool matches(const std::string& name, const char* filter) {
    if (!filter[0]) return true;
    const auto lower = [](unsigned char c) { return static_cast<char>(std::tolower(c)); };
    std::string a, b = filter;
    for (const char c : name) a += lower(static_cast<unsigned char>(c));
    for (auto& c : b) c = lower(static_cast<unsigned char>(c));
    return a.find(b) != std::string::npos;
}

void banner(const std::string& title, const std::string& line, float scale) {
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.22f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.f * scale, 10.f * scale));
    if (ImGui::Begin("##tradebanner", nullptr, flags)) {
        if (!title.empty()) ImGui::TextUnformatted(title.c_str());
        if (!line.empty()) ImGui::TextDisabled("%s", line.c_str());
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

std::string keyName() {
    const int k = g_key.load();
    if ((k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9')) return std::string(1, static_cast<char>(k));
    return std::format("key {:X}", k);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.trade;
    g_key = s.tradeKey > 0 ? s.tradeKey : 0x4A;
    g_range = s.tradeRange;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "trade: {} (key {}, within {:.0f} m)", s.trade ? "on" : "off (trade = 0)", keyName(), s.tradeRange);
    }
}

bool enabled() { return g_on; }

std::vector<Trade> take() {
    std::scoped_lock lock(g_mtx);
    std::vector<Trade> out;
    out.swap(g_out);
    return out;
}

void ask(PlayerId who) {
    std::scoped_lock lock(g_mtx);
    if (g_phase == Phase::None) g_askRequest = who;
}

void apply(const Trade& t) {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    std::unique_lock lock(g_mtx);
    switch (t.step) {
        case TradeStep::Ask:
            if (g_phase != Phase::None) return;  // the host's table already said "busy" for us
            g_partner = t.from;
            g_phase = Phase::Asked;
            g_phaseAt = clock::now();
            LOG_I(Sync, "trade: player {} ('{}') asks to trade", static_cast<int>(t.from), nameOfPlayer(t.from));
            break;
        case TradeStep::Agree:
            if (t.from != g_partner || (g_phase != Phase::Asking && g_phase != Phase::Asked)) return;
            openWindow();
            break;
        case TradeStep::Offer: {
            if (t.from != g_partner || g_phase != Phase::Open) return;
            g_theirRev = t.revision;
            g_weReady = g_theyReady = false;
            g_theirs.clear();
            for (const auto& it : t.items) {
                Row r;
                r.item = it;
                r.name = itemName(it.item, it.mods);
                g_theirs.push_back(std::move(r));
            }
            LOG_I(Sync, "trade: player {} now offers {} (offer {})", static_cast<int>(t.from), listText(t.items), t.revision);
            break;
        }
        case TradeStep::Ready:
            if (t.from == g_partner && g_phase == Phase::Open) g_theyReady = true;
            break;
        case TradeStep::NotReady:
            if (t.from == g_partner && g_phase == Phase::Open) g_theyReady = false;
            break;
        case TradeStep::Cancel: {
            if (t.from != g_partner || g_phase == Phase::None) return;
            const auto who = nameOfPlayer(g_partner);
            const auto was = g_phase;
            reset();
            say(was == Phase::Asking ? who + " is busy or did not want to trade." : "Trade with " + who + " cancelled.");
            LOG_I(Sync, "trade: cancelled by player {} (or the host's table)", static_cast<int>(t.from));
            break;
        }
        case TradeStep::Done: {
            if (g_phase != Phase::Open || t.from != g_partner) {
                LOG_W(Sync, "trade: 'done' from player {} without an open trade with them; nothing moved", static_cast<int>(t.from));
                return;
            }
            const auto who = nameOfPlayer(g_partner);
            reset();
            lock.unlock();
            if (!player) return;
            std::int32_t short_ = 0;
            for (const auto& it : t.gives) {
                const auto gone = takeFromPlayer(player, it);
                if (gone < it.count) {
                    short_ += it.count - gone;
                    LOG_W(Sync, "trade: we were to give {} x{} but only {} were still in the inventory", itemName(it.item, it.mods),
                          it.count, gone);
                }
            }
            for (const auto& it : t.items) giveToPlayer(player, it);
            const auto text = std::format("Trade with {} done. You gave {}. You got {}.", who, listText(t.gives), listText(t.items));
            LOG_I(Sync, "trade: {}{}", text, short_ ? std::format(" ({} items we offered were gone by then)", short_) : "");
            CoopService::get().addChatLine("* " + text);
            RE::SendHUDMessage::ShowHUDMessage(std::format("Trade with {} done.", who).c_str(), nullptr, false, true);
            lock.lock();
            say(text, 8);
            break;
        }
    }
}

void onFrame() {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    const bool running = CoopService::get().running();
    const auto now = clock::now();
    const auto* ui = RE::UI::GetSingleton();

    PlayerId askWho = kNoPlayer;
    bool wantAsk = false;
    Phase phase;
    {
        std::scoped_lock lock(g_mtx);
        phase = g_phase;
        if (g_askRequest != kNoPlayer) {
            askWho = g_askRequest;
            g_askRequest = kNoPlayer;
            wantAsk = running;
        }
    }
    if (!running || !player || !player->parentCell) {
        // A loading screen (or no session at all): an open trade ends, nothing has moved.
        std::scoped_lock lock(g_mtx);
        if (g_phase != Phase::None) {
            if (running) push(TradeStep::Cancel);
            LOG_I(Sync, "trade: our character is not in the world (or no session); trade closed");
            reset();
        }
        g_keyWas = false;
        return;
    }

    // The trade key. Not while typing in the Co-op window or a game menu, except to close
    // our own trade window.
    const bool held = overlay::keyHeld(g_key.load());
    const bool pressed = held && !g_keyWas;
    g_keyWas = held;
    const bool typing = (overlay::isOpen() && phase != Phase::Open) || (ui && ui->menuMode != 0);
    if (pressed && !typing) {
        if (phase == Phase::None) wantAsk = true;
        else {
            std::scoped_lock lock(g_mtx);
            if (g_phase == Phase::Asked) {
                // The host's table tells the asker; our own window opens now. If the asker
                // took the request back a moment ago, the table answers with Cancel.
                push(TradeStep::Agree);
                LOG_I(Sync, "trade: we agreed to trade with player {}", static_cast<int>(g_partner));
                openWindow();
            } else if (g_phase == Phase::Asking) {
                push(TradeStep::Cancel);
                reset();
                say("Trade request taken back.");
            }
            // Open: the key types into the filter box; the window has its own CANCEL.
        }
    }
    if (wantAsk && phase == Phase::None) startAsk(player, askWho);

    std::scoped_lock lock(g_mtx);
    if ((g_phase == Phase::Asking || g_phase == Phase::Asked) && now - g_phaseAt > kAskFor) {
        const auto who = nameOfPlayer(g_partner);
        const bool ours = g_phase == Phase::Asking;
        push(TradeStep::Cancel);
        reset();
        say(ours ? who + " did not answer the trade request." : "The trade request from " + who + " ran out.");
    }
    if (g_phase != Phase::Open) return;
    // The Co-op key (F6) closed the overlay under the window: that ends the trade.
    if (g_wantOverlay && !overlay::isOpen() && now - g_overlayAt > std::chrono::seconds(1)) {
        g_wantOverlay = false;
        push(TradeStep::Cancel);
        const auto who = nameOfPlayer(g_partner);
        reset();
        say("Trade with " + who + " cancelled.");
        LOG_I(Sync, "trade: the window was closed; cancelled");
        return;
    }
    // What we carry changes while the window is open (a pick-up script, a chem used): the
    // list follows, and an offer of more than we still have shrinks.
    if (now >= g_nextRead) {
        g_nextRead = now + std::chrono::milliseconds(500);
        auto fresh = readOurs(player);
        bool changed = false;
        for (auto& r : fresh) {
            for (const auto& old : g_mine)
                if (old.item.item == r.item.item && old.item.mods == r.item.mods) r.offered = (std::min)(old.offered, r.item.count);
        }
        for (const auto& old : g_mine) {
            if (old.offered <= 0) continue;
            std::int32_t now_ = 0;
            for (const auto& r : fresh)
                if (old.item.item == r.item.item && old.item.mods == r.item.mods) now_ = r.offered;
            changed = changed || now_ != old.offered;
        }
        g_mine = std::move(fresh);
        if (changed) {
            sendOffer();
            say("Your offer changed: you no longer carry all of it.");
            LOG_I(Sync, "trade: our inventory changed under the offer; offer {} sent", g_myRev);
        }
    }
}

bool draw(const CoopStatus& st, float scale, bool menuOpen) {
    if (!g_on) return false;
    std::scoped_lock lock(g_mtx);
    for (const auto& m : st.party) g_names[m.id] = m.name;
    const auto now = clock::now();
    const bool note = !g_note.empty() && now < g_noteUntil;
    if (g_phase == Phase::None) {
        if (note) banner(g_note, "", scale);
        return false;
    }
    const auto who = nameOfPlayer(g_partner);
    if (g_phase == Phase::Asking) {
        banner("Asked " + who + " to trade...", keyName() + " takes it back", scale);
        return false;
    }
    if (g_phase == Phase::Asked) {
        banner(who + " wants to trade", "Press " + keyName() + " to open the trade window", scale);
        return false;
    }
    if (!menuOpen) {
        banner("Trading with " + who, "opening...", scale);
        return false;
    }

    static char filter[48] = {};
    const auto& io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(900 * scale, 620 * scale), ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::Begin("Trade", nullptr, ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::End();
        return true;
    }
    ui::theme::titleBar(("TRADE WITH " + who).c_str(), "F6  CANCEL");
    bool offerChanged = false;
    const float footer = ImGui::GetFrameHeightWithSpacing() * 3.2f;
    const float half = ImGui::GetContentRegionAvail().x * 0.5f - 6.f * scale;
    const float bodyH = (std::max)(ImGui::GetContentRegionAvail().y - footer, 200.f * scale);

    // Left: what we carry.
    ImGui::BeginChild("mine", ImVec2(half, bodyH));
    ui::theme::section("YOU CARRY");
    ImGui::SetNextItemWidth(-1.f);
    ImGui::InputTextWithHint("##tradefilter", "Filter by name", filter, sizeof(filter));
    ImGui::TextDisabled("+1 / +10 / ALL puts it on the table. Worn or held items are not listed.");
    if (ImGui::BeginChild("minelist", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        int shown = 0;
        for (std::size_t i = 0; i < g_mine.size(); ++i) {
            auto& r = g_mine[i];
            const std::int32_t free_ = r.item.count - r.offered;
            if (free_ <= 0 || !matches(r.name, filter)) continue;
            if (++shown > 400) break;
            ImGui::PushID(static_cast<int>(i));
            std::int32_t add = 0;
            if (ui::theme::button("+1")) add = 1;
            ImGui::SameLine();
            if (free_ > 1) {
                if (ui::theme::button("+10")) add = 10;
                ImGui::SameLine();
                if (ui::theme::button("ALL")) add = free_;
                ImGui::SameLine();
            }
            ImGui::Text("%s  x%d", r.name.c_str(), free_);
            if (add > 0) {
                r.offered += (std::min)(add, free_);
                offerChanged = true;
            }
            ImGui::PopID();
        }
        if (shown == 0) ImGui::TextDisabled(g_mine.empty() ? "nothing you could trade" : "nothing matches");
    }
    ImGui::EndChild();
    ImGui::EndChild();
    ImGui::SameLine();

    // Right: both offers.
    ImGui::BeginChild("table", ImVec2(0, bodyH));
    ui::theme::section("YOU GIVE");
    if (ImGui::BeginChild("give", ImVec2(0, bodyH * 0.45f), ImGuiChildFlags_Borders)) {
        bool any = false;
        for (std::size_t i = 0; i < g_mine.size(); ++i) {
            auto& r = g_mine[i];
            if (r.offered <= 0) continue;
            any = true;
            ImGui::PushID(static_cast<int>(i));
            if (ui::theme::button("-1")) {
                --r.offered;
                offerChanged = true;
            }
            ImGui::SameLine();
            if (ui::theme::button("TAKE BACK")) {
                r.offered = 0;
                offerChanged = true;
            }
            ImGui::SameLine();
            ImGui::Text("%s  x%d", r.name.c_str(), r.offered);
            ImGui::PopID();
        }
        if (!any) ImGui::TextDisabled("nothing yet");
    }
    ImGui::EndChild();
    ui::theme::section("YOU GET");
    if (ImGui::BeginChild("get", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        if (g_theirs.empty()) ImGui::TextDisabled("%s offers nothing yet", who.c_str());
        for (const auto& r : g_theirs) ImGui::Text("%s  x%d", r.name.c_str(), r.item.count);
    }
    ImGui::EndChild();
    ImGui::EndChild();

    if (offerChanged) sendOffer();

    // Footer: who is ready, the buttons.
    ImGui::Separator();
    if (g_weReady && g_theyReady) ImGui::TextUnformatted("Both ready: trading...");
    else if (g_theyReady) ImGui::Text("%s is READY. Press READY to trade.", who.c_str());
    else if (g_weReady) ImGui::Text("You are ready. Waiting for %s...", who.c_str());
    else ImGui::TextDisabled("Nothing moves until both players are ready. Changing an offer takes \"ready\" back.");
    if (note) ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.3f, 1.f), "%s", g_note.c_str());
    if (ui::theme::option(g_weReady ? "READY  (click to take back)" : "READY", g_weReady)) {
        g_weReady = !g_weReady;
        push(g_weReady ? TradeStep::Ready : TradeStep::NotReady);
    }
    ImGui::SameLine();
    if (ui::theme::button("CANCEL", 160 * scale)) {
        push(TradeStep::Cancel);
        reset();
        say("Trade with " + who + " cancelled.");
    }
    ui::theme::scanlines();
    ImGui::End();
    return true;
}

void clear() {
    std::scoped_lock lock(g_mtx);
    if (g_phase != Phase::None) LOG_I(Sync, "trade: the session ended; trade closed, nothing moved");
    reset();
    g_out.clear();  // nobody is left to tell
    g_askRequest = kNoPlayer;
}

}  // namespace wp::plugin::trade
