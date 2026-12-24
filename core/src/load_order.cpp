#include "wp/load_order.h"

#include <algorithm>
#include <cctype>

namespace wp {
namespace {

struct DlcInfo {
    const char* file;
    const char* name;
};
constexpr DlcInfo kDlc[kDlcCount] = {
    {"DLCRobot.esm", "Automatron"},
    {"DLCworkshop01.esm", "Wasteland Workshop"},
    {"DLCCoast.esm", "Far Harbor"},
    {"DLCworkshop02.esm", "Contraptions Workshop"},
    {"DLCworkshop03.esm", "Vault-Tec Workshop"},
    {"DLCNukaWorld.esm", "Nuka-World"},
};

std::string lower(std::string_view s) {
    std::string out(s);
    for (auto& ch : out) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

}  // namespace

const char* dlcFile(Dlc d) { return d < Dlc::Count ? kDlc[static_cast<std::size_t>(d)].file : ""; }
const char* dlcName(Dlc d) { return d < Dlc::Count ? kDlc[static_cast<std::size_t>(d)].name : "?"; }

std::uint8_t dlcMask(const LoadOrder& lo) {
    std::uint8_t mask = 0;
    for (const auto& p : lo.plugins) {
        const auto name = lower(p.name);
        for (std::size_t i = 0; i < kDlcCount; ++i)
            if (name == lower(kDlc[i].file)) mask = static_cast<std::uint8_t>(mask | (1u << i));
    }
    return mask;
}

std::string dlcList(std::uint8_t mask) {
    std::string out;
    for (std::size_t i = 0; i < kDlcCount; ++i) {
        if (!(mask & (1u << i))) continue;
        if (!out.empty()) out += ", ";
        out += kDlc[i].name;
    }
    return out.empty() ? "none" : out;
}

std::string dlcRefusal(std::uint8_t host, std::uint8_t guest, DlcRule rule) {
    const auto guestLacks = static_cast<std::uint8_t>(host & ~guest);
    const auto hostLacks = static_cast<std::uint8_t>(guest & ~host);
    if (rule == DlcRule::Any || (!guestLacks && !hostLacks)) return {};
    if (guestLacks && rule != DlcRule::Any) {
        std::string out = "the host plays with " + dlcList(guestLacks) + ", which your game doesn't have";
        if (hostLacks && rule == DlcRule::Same) out += "; you have " + dlcList(hostLacks) + ", which the host doesn't";
        return out;
    }
    if (hostLacks && rule == DlcRule::Same)
        return "you have " + dlcList(hostLacks) + ", which the host doesn't; this host only takes players with the same DLC";
    return {};
}

std::string dlcWarning(std::uint8_t host, std::uint8_t guest) {
    const auto guestLacks = static_cast<std::uint8_t>(host & ~guest);
    const auto hostLacks = static_cast<std::uint8_t>(guest & ~host);
    std::string out;
    if (guestLacks)
        out = "Your game doesn't have " + dlcList(guestLacks) + ": you can't see its enemies and items or follow the host into its areas.";
    if (hostLacks) {
        if (!out.empty()) out += " ";
        out += "The host doesn't have " + dlcList(hostLacks) + ": its places and quests are not part of this session.";
    }
    return out;
}

FormMap::FormMap() {
    for (std::size_t i = 0; i < full_.size(); ++i) full_[i] = static_cast<std::uint16_t>(i);
}

FormMap FormMap::between(const LoadOrder& from, const LoadOrder& to) {
    FormMap m;
    // An empty list on either side (an old build, a test) changes nothing.
    if (from.plugins.empty() || to.plugins.empty()) return m;
    std::unordered_map<std::string, std::uint16_t> toFull, toLight;
    for (const auto& p : to.plugins) (p.light ? toLight : toFull).emplace(lower(p.name), p.index);
    for (auto& v : m.full_) v = kNone;
    // FE holds the light plugins and FF what was made while playing; neither is a full plugin's.
    m.full_[0xFE] = 0xFE;
    m.full_[0xFF] = 0xFF;
    bool lightSame = true;
    for (const auto& p : from.plugins) {
        const auto name = lower(p.name);
        if (!p.light) {
            if (p.index > 0xFD) continue;
            const auto it = toFull.find(name);
            if (it == toFull.end() || it->second > 0xFD) {
                m.missing_.push_back(p.name);
                continue;
            }
            m.full_[p.index] = it->second;
            if (it->second != p.index) ++m.renumbered_;
        } else {
            const auto it = toLight.find(name);
            if (it == toLight.end()) {
                m.missing_.push_back(p.name);
                lightSame = false;
                continue;
            }
            m.light_[static_cast<std::uint16_t>(p.index & 0xFFF)] = static_cast<std::uint16_t>(it->second & 0xFFF);
            if (it->second != p.index) {
                ++m.renumbered_;
                lightSame = false;
            }
        }
    }
    // Numbers `from` doesn't use at all name nothing there; they stay kNone, which makes
    // such an id kMissingForm, unless nothing differs and the map is skipped altogether.
    m.identity_ = m.renumbered_ == 0 && m.missing_.empty() && lightSame;
    return m;
}

std::uint32_t FormMap::operator()(std::uint32_t id) const {
    if (identity_ || !id || id >= kMadeWhilePlaying || id == kMissingForm) return id;
    const auto top = id >> 24;
    if (top == 0xFE) {
        const auto it = light_.find(static_cast<std::uint16_t>((id >> 12) & 0xFFF));
        if (it == light_.end()) return kMissingForm;
        return 0xFE000000u | (static_cast<std::uint32_t>(it->second) << 12) | (id & 0xFFFu);
    }
    const auto to = full_[top];
    if (to == kNone) return kMissingForm;
    return (static_cast<std::uint32_t>(to) << 24) | (id & 0x00FFFFFFu);
}

namespace {

// Walks every record id of a message. `lost` counts ids whose plugin the other game lacks.
struct Mapper {
    const FormMap& f;
    mutable int    lost = 0;

    void id(std::uint32_t& v) const {
        const auto to = f(v);
        if (to == kMissingForm && v != kMissingForm) ++lost;
        v = to;
    }
    // An id that may be missing without the message losing its point: it becomes "not known".
    void soft(std::uint32_t& v) const {
        const auto to = f(v);
        v = to == kMissingForm ? 0u : to;
    }
    // Lists: what the other game doesn't have is left out, the rest stays.
    template <class T, class Fn>
    void each(std::vector<T>& v, Fn&& fn) const {
        const int before = lost;
        std::erase_if(v, [&](T& x) {
            const int was = lost;
            fn(x);
            return lost != was;
        });
        lost = before;
    }
    void ids(std::vector<std::uint32_t>& v) const { each(v, [&](std::uint32_t& x) { id(x); }); }
    void state(ActorState& s) const { soft(s.furniture); soft(s.furnitureBase); }
    void item(EquippedItem& e) const { id(e.form); ids(e.mods); }
    void items(std::vector<EquippedItem>& v) const { each(v, [&](EquippedItem& e) { item(e); }); }
    void objects(std::vector<ObjectState>& v) const { each(v, [&](ObjectState& o) { id(o.ref); id(o.base); }); }

    // Nothing in them names a record.
    void operator()(Hello&) const {}
    void operator()(Welcome&) const {}
    void operator()(Reject&) const {}
    void operator()(PlayerJoined&) const {}
    void operator()(PlayerLeft&) const {}
    void operator()(Heartbeat&) const {}
    void operator()(OwnershipChange&) const {}
    void operator()(Chat&) const {}
    void operator()(Ping&) const {}
    void operator()(Pong&) const {}
    void operator()(AnimEvent&) const {}
    void operator()(NpcGone&) const {}
    void operator()(PlayerLife&) const {}
    void operator()(StimpakRequest&) const {}
    void operator()(StimpakUsed&) const {}
    void operator()(RespawnRequest&) const {}
    void operator()(CatchUp&) const {}
    void operator()(TimeSkip&) const {}

    // Lists and states: always delivered, without what the other game lacks.
    void operator()(ActorSnapshot& m) const { state(m.state); }
    void operator()(SnapshotBatch& m) const { for (auto& s : m.states) state(s); }
    void operator()(Appearance& m) const {
        const int before = lost;
        id(m.race);   // unknown race: the receiver keeps its stand-in's own
        lost = before;
        ids(m.headParts);
        soft(m.hairColor);
        soft(m.facialHairColor);
        soft(m.faceDetails);
    }
    void operator()(Equipment& m) const { items(m.items); }
    void operator()(NpcGear& m) const { items(m.items); }
    void operator()(ObjectMoves& m) const { objects(m.objects); }
    void operator()(ObjectRest& m) const { objects(m.objects); }
    void operator()(Shots& m) const {
        // A shot of a weapon the receiver lacks is still a shot: its records become "not known".
        for (auto& s : m.shots) { soft(s.weapon); soft(s.ammo); soft(s.projectile); }
        for (auto& i : m.impacts) soft(i.target);
    }
    void operator()(WorldState& m) const { soft(m.weather); soft(m.region); }
    void operator()(PlayerArea& m) const {
        // An area of a DLC the receiver lacks stays "somewhere we can't be" (kMissingForm).
        const int before = lost;
        id(m.area);
        lost = before;
    }
    void operator()(ContainerContents& m) const {
        id(m.container);
        each(m.items, [&](ContainerItem& i) { id(i.item); ids(i.mods); });
    }
    void operator()(PlayerFx& m) const { ids(m.chems); }
    void operator()(MapMarkers& m) const { each(m.markers, [&](MarkerState& k) { id(k.ref); }); }
    void operator()(Encounter& m) const {
        id(m.quest);
        soft(m.trigger);
        each(m.roles, [&](EncounterRole& r) { id(r.ref); });
    }

    // One thing each: without its record there is nothing to tell (see mapForms).
    void operator()(InteractRequest& m) const { id(m.refForm); id(m.itemForm); }
    void operator()(InteractResult& m) const { id(m.refForm); }
    void operator()(HitEvent& m) const { soft(m.weaponForm); }
    void operator()(NpcSpawn& m) const { id(m.refForm); id(m.baseForm); }
    void operator()(ObjectGone& m) const { id(m.ref); }
    void operator()(PartyRespawn& m) const { soft(m.place); }   // 0: the receiver's own fallback
    void operator()(ContainerChange& m) const { id(m.container); id(m.item); }
    void operator()(Collected& m) const { id(m.item); soft(m.ref); }
    void operator()(OpenState& m) const { id(m.ref); }
    void operator()(LockState& m) const { id(m.ref); }
    void operator()(TriggerEnter& m) const { id(m.trigger); }
    void operator()(Destruction& m) const { id(m.ref); }
    void operator()(QuestProgress& m) const { id(m.quest); }
    void operator()(RadioLine& m) const { id(m.scene); id(m.topic); id(m.info); }
    void operator()(KillXp& m) const { id(m.actor); }
    void operator()(QuestReward& m) const { id(m.item); soft(m.quest); }
    void operator()(WorkshopChange& m) const { id(m.ref); id(m.base); soft(m.workshop); }
    void operator()(Thrown& m) const { id(m.weapon); id(m.projectile); soft(m.explosion); }
    void operator()(FactionState& m) const { id(m.faction); id(m.other); }
    void operator()(StoryEvent& m) const {
        switch (m.kind) {
            case StoryKind::TalkBegan:
            case StoryKind::TalkEnded: soft(m.a); soft(m.b); break;   // the NPC and its record
            case StoryKind::WorldValue: id(m.a); break;               // the global
            case StoryKind::Scene: id(m.a); break;                    // the scene; b is its phase
            case StoryKind::Made: id(m.a); break;                     // the item; b is how many
        }
    }
    void operator()(WorldSwitch& m) const { id(m.ref); soft(m.base); }
    void operator()(SettlementFact& m) const {
        id(m.subject.ref);
        id(m.x.ref);
        id(m.y.ref);
        // Value: the actor value's record; Wire: the wire's record. The others don't use it.
        if (m.kind == FactKind::Value || m.kind == FactKind::Wire) id(m.a);
    }
    void operator()(LimbsOff& m) const { id(m.actor); }
    void operator()(Mutation& m) const { id(m.actor); soft(m.spell); }

    // Dec 24 round. Nothing in these names a record.
    void operator()(CampaignMark&) const {}
    void operator()(Succession&) const {}
    void operator()(HandoverState&) const {}   // the old host's records: see ClientSession::takeover
    void operator()(HostHandover&) const {}
    void operator()(PartyScaling&) const {}
    // Lists: delivered without what the other game lacks.
    void operator()(StateCheck& m) const { each(m.entries, [&](StateEntry& e) { id(e.ref); }); }
    void operator()(StateFix& m) const { each(m.entries, [&](StateEntry& e) { id(e.ref); }); }
    void operator()(Trade& m) const {
        each(m.items, [&](ContainerItem& i) { id(i.item); ids(i.mods); });
        each(m.gives, [&](ContainerItem& i) { id(i.item); ids(i.mods); });
    }
    void operator()(PartyVote& m) const { id(m.quest); }
    void operator()(AllyEvent& m) const {
        id(m.actor);
        if (m.kind == AllyKind::Effect) { id(m.a); soft(m.b); }   // the spell and its effect; else `a` is a player
        each(m.items, [&](AllyItem& i) { id(i.item); });
    }
    void operator()(Stewards&) const {}
    void operator()(ZoneStates& m) const { each(m.zones, [&](ZoneInfo& z) { id(z.zone); }); }
    void operator()(PlaceStates& m) const { each(m.places, [&](PlaceState& p) { id(p.location); }); }
    void operator()(NpcLoot& m) const {
        id(m.actor);
        each(m.items, [&](ContainerItem& i) { id(i.item); ids(i.mods); });
    }
    void operator()(ActorFate& m) const { id(m.actor); }
    void operator()(NpcClaim& m) const { id(m.refForm); id(m.baseForm); }
    void operator()(HazardSpawn& m) const {
        id(m.base);
        const int before = lost;
        id(m.area);    // as PlayerArea
        lost = before;
    }
    void operator()(SuitWear& m) const { ids(m.pieces); }
    void operator()(Paper& m) const { id(m.item); soft(m.ref); }
    void operator()(PlayerStatus& m) const { ids(m.addictions); ids(m.illnesses); ids(m.perks); }
    void operator()(CombatFx& m) const {
        // What the receiver's game lacks becomes "not known": a stagger is still a stagger.
        soft(m.form);
        soft(m.target);
        ids(m.extra);
    }
    void operator()(PartyPing& m) const {
        soft(m.ref);   // the marked enemy: without it the ping is a spot
        const int before = lost;
        id(m.area);    // as PlayerArea
        lost = before;
    }
};

}  // namespace

bool mapForms(Message& msg, const FormMap& map) {
    if (map.identity()) return true;
    Mapper mapper{map};
    std::visit(mapper, msg);
    return mapper.lost == 0;
}

}  // namespace wp
