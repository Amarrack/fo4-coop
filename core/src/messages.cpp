#include "wp/messages.h"

#include <algorithm>
#include <cmath>
#include <numbers>

#include "wp/bitstream.h"

namespace wp {
namespace {

constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
constexpr float kMaxSpeed = 2048.0f;  // game units per second, generous for sprint + vertibird
constexpr std::size_t kMaxChat = 256;
constexpr float kAnimRange = 1024.0f;  // graph floats are speeds (units/s) or angles; 16 bits gives ~0.03 steps

float wrapAngle(float a) {
    if (!std::isfinite(a)) return 0.0f;
    a = std::fmod(a, kTwoPi);
    return a < 0.0f ? a + kTwoPi : a;
}

void put(BitWriter& w, const ActorState& s) {
    w.writeU32(s.id);
    w.writeU32(s.tick);
    w.writeFloat(s.pos.x);
    w.writeFloat(s.pos.y);
    w.writeFloat(s.pos.z);
    w.writeQuantized(s.vel.x, -kMaxSpeed, kMaxSpeed, 14);
    w.writeQuantized(s.vel.y, -kMaxSpeed, kMaxSpeed, 14);
    w.writeQuantized(s.vel.z, -kMaxSpeed, kMaxSpeed, 14);
    w.writeQuantized(s.yaw, 0.0f, kTwoPi, 12);
    w.writeBits(s.locomotion, 2);
    w.writeU8(s.flags);
    w.writeQuantized(s.health, 0.0f, 1.0f, 8);
    const int n = std::min<int>(s.animCount, kMaxAnimFloats);
    w.writeBits(static_cast<std::uint32_t>(n), 6);
    // Two bits say how each value travels: 0 = number in +-1024 in 16 bits, 1 = any
    // number in 32 bits, 2 = whole number 0..255 in 8 bits, 3 = any whole number in 32.
    for (int i = 0; i < n; ++i) {
        const float v = s.anim[i];
        if ((s.animStepped >> i) & 1u) {
            const auto whole = static_cast<std::int32_t>(std::lround(std::clamp(v, -2.0e9f, 2.0e9f)));
            if (whole >= 0 && whole <= 255) {
                w.writeBits(2, 2);
                w.writeBits(static_cast<std::uint32_t>(whole), 8);
            } else {
                w.writeBits(3, 2);
                w.writeU32(static_cast<std::uint32_t>(whole));
            }
        } else if (v >= -kAnimRange && v <= kAnimRange) {
            w.writeBits(0, 2);
            w.writeQuantized(v, -kAnimRange, kAnimRange, 16);
        } else {
            w.writeBits(1, 2);
            w.writeFloat(v);
        }
    }
    w.writeBool(s.animBools != 0);
    if (s.animBools) {
        const bool wide = s.animBools > 0xFFFFu;  // flags past the 16th are rare
        w.writeBool(wide);
        if (wide) w.writeU32(s.animBools);
        else w.writeU16(static_cast<std::uint16_t>(s.animBools));
    }
    w.writeBool(s.furniture != 0);
    if (s.furniture) {
        w.writeU32(s.furniture);
        w.writeU32(s.furnitureBase);
    }
}

ActorState getActorState(BitReader& r) {
    ActorState s;
    s.id = r.readU32();
    s.tick = r.readU32();
    s.pos.x = r.readFloat();
    s.pos.y = r.readFloat();
    s.pos.z = r.readFloat();
    s.vel.x = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
    s.vel.y = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
    s.vel.z = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
    s.yaw = r.readQuantized(0.0f, kTwoPi, 12);
    s.locomotion = static_cast<std::uint16_t>(r.readBits(2));
    s.flags = r.readU8();
    s.health = r.readQuantized(0.0f, 1.0f, 8);
    const int sent = static_cast<int>(r.readBits(6));
    s.animCount = static_cast<std::uint8_t>(std::min(sent, kMaxAnimFloats));
    for (int i = 0; i < sent; ++i) {
        float v = 0;
        bool  stepped = false;
        switch (r.readBits(2)) {
            case 0: v = r.readQuantized(-kAnimRange, kAnimRange, 16); break;
            case 1: v = r.readFloat(); break;
            case 2: v = static_cast<float>(r.readBits(8)); stepped = true; break;
            default: v = static_cast<float>(static_cast<std::int32_t>(r.readU32())); stepped = true; break;
        }
        if (i >= kMaxAnimFloats) continue;  // a newer peer sent more than we keep
        s.anim[i] = std::isfinite(v) ? v : 0.0f;
        if (stepped) s.animStepped |= std::uint64_t{1} << i;
    }
    if (r.readBool()) s.animBools = r.readBool() ? r.readU32() : r.readU16();
    if (r.readBool()) {
        s.furniture = r.readU32();
        s.furnitureBase = r.readU32();
    }
    return s;
}

void put(BitWriter& w, const PlayerInfo& p) {
    w.writeU8(p.id);
    w.writeString(p.name);
}

PlayerInfo getPlayerInfo(BitReader& r) {
    PlayerInfo p;
    p.id = r.readU8();
    p.name = r.readString();
    return p;
}

struct Encoder {
    BitWriter& w;
    void operator()(const Hello& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Hello));
        w.writeU16(m.protocol);
        w.writeString(m.gameVersion);
        w.writeString(m.modVersion);
        w.writeU64(m.loadOrderHash);
        w.writeString(m.name);
        w.writeU64(m.session);
        w.writeU64(m.key);
        w.writeU8(m.was);
        w.writeBool(m.resume);
        w.writeU16(m.listenPort);
        w.writeU8(m.dlc);
    }
    void operator()(const Succession& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Succession));
        w.writeU8(m.heir);
        w.writeString(m.address.substr(0, 128));
    }
    void operator()(const HostHandover& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::HostHandover));
        w.writeU8(m.heir);
        w.writeString(m.address.substr(0, 128));
    }
    void operator()(const HandoverState& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::HandoverState));
        w.writeU32(m.backup);
        w.writeU16(m.part);
        w.writeU16(m.parts);
        const auto n = std::min(m.bytes.size(), kHandoverPartBytes);
        w.writeU16(static_cast<std::uint16_t>(n));
        for (std::size_t i = 0; i < n; ++i) w.writeU8(m.bytes[i]);
    }
    void operator()(const Welcome& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Welcome));
        w.writeU8(m.yourId);
        w.writeU32(m.yourAvatar);
        w.writeU32(m.hostTick);
        w.writeBits(m.difficulty, 3);
        w.writeU8(static_cast<std::uint8_t>(m.players.size()));
        for (const auto& p : m.players) put(w, p);
        w.writeU8(m.hostId);
        w.writeU64(m.session);
        w.writeU64(m.key);
        w.writeBool(m.resumed);
        w.writeU8(m.dlc);
        w.writeBits(m.dlcRule, 2);
        w.writeU16(static_cast<std::uint16_t>(m.plugins.size()));
        for (const auto& p : m.plugins) {
            w.writeBits(p.light ? 1 : 0, 1);
            w.writeBits(p.index, 12);
            w.writeString(p.name);
        }
    }
    void operator()(const Reject& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Reject));
        w.writeU8(static_cast<std::uint8_t>(m.reason));
        w.writeString(m.detail);
    }
    void operator()(const PlayerJoined& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerJoined));
        put(w, m.player);
        w.writeU32(m.avatar);
    }
    void operator()(const PlayerLeft& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerLeft));
        w.writeU8(m.id);
    }
    void operator()(const Heartbeat& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Heartbeat));
        w.writeU32(m.tick);
    }
    void operator()(const Ping& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Ping));
        w.writeU32(m.seq);
        w.writeU32(m.sentMs);
    }
    void operator()(const Pong& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Pong));
        w.writeU32(m.seq);
        w.writeU32(m.sentMs);
    }
    void operator()(const ActorSnapshot& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ActorSnapshot));
        put(w, m.state);
    }
    void operator()(const OwnershipChange& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::OwnershipChange));
        w.writeU32(m.id);
        w.writeU8(m.owner);
    }
    void operator()(const InteractRequest& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::InteractRequest));
        w.writeU16(m.requestId);
        w.writeU32(m.refForm);
        w.writeU8(static_cast<std::uint8_t>(m.action));
        w.writeU32(m.itemForm);
        w.writeU16(m.count);
    }
    void operator()(const InteractResult& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::InteractResult));
        w.writeU16(m.requestId);
        w.writeU32(m.refForm);
        w.writeU8(static_cast<std::uint8_t>(m.action));
        w.writeU8(m.by);
        w.writeBool(m.accepted);
    }
    void operator()(const HitEvent& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::HitEvent));
        w.writeU32(m.attacker);
        w.writeU32(m.target);
        w.writeU32(m.weaponForm);
        w.writeU8(m.limb);
        w.writeFloat(m.damage);
    }
    void operator()(const Chat& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Chat));
        w.writeU8(m.from);
        w.writeString(m.text.substr(0, kMaxChat));
    }
    void operator()(const NpcSpawn& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::NpcSpawn));
        w.writeU32(m.id);
        w.writeU32(m.refForm);
        w.writeU32(m.baseForm);
    }
    void operator()(const NpcGone& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::NpcGone));
        w.writeU32(m.id);
    }
    void operator()(const SnapshotBatch& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::SnapshotBatch));
        const auto n = std::min(m.states.size(), kMaxBatchStates);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) put(w, m.states[i]);
    }
    void putObjects(MsgType type, const std::vector<ObjectState>& objects) {
        w.writeU8(static_cast<std::uint8_t>(type));
        const auto n = std::min(objects.size(), kMaxBatchObjects);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            const auto& o = objects[i];
            w.writeU8(o.owner);
            w.writeU32(o.ref);
            w.writeU32(o.base);
            w.writeFloat(o.pos.x);
            w.writeFloat(o.pos.y);
            w.writeFloat(o.pos.z);
            w.writeQuantized(wrapAngle(o.angle.x), 0.0f, kTwoPi, 14);
            w.writeQuantized(wrapAngle(o.angle.y), 0.0f, kTwoPi, 14);
            w.writeQuantized(wrapAngle(o.angle.z), 0.0f, kTwoPi, 14);
            w.writeQuantized(o.vel.x, -kMaxSpeed, kMaxSpeed, 14);
            w.writeQuantized(o.vel.y, -kMaxSpeed, kMaxSpeed, 14);
            w.writeQuantized(o.vel.z, -kMaxSpeed, kMaxSpeed, 14);
            w.writeU16(o.count);
            w.writeU8(o.itemOf);
        }
    }
    void operator()(const ObjectMoves& m) { putObjects(MsgType::ObjectMoves, m.objects); }
    void operator()(const ObjectRest& m) { putObjects(MsgType::ObjectRest, m.objects); }
    void operator()(const ObjectGone& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ObjectGone));
        w.writeU8(m.owner);
        w.writeU32(m.ref);
    }
    void operator()(const WorldState& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::WorldState));
        w.writeU32(m.weather);
        w.writeFloat(m.gameHour);
        w.writeFloat(m.timeScale);
        w.writeFloat(m.daysPassed);
        w.writeU16(m.year);
        w.writeU8(m.month);
        w.writeU8(m.day);
        w.writeU32(m.region);
        w.writeU16(m.skyAgeSec);
    }
    void operator()(const TimeSkip& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::TimeSkip));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.phase));
        w.writeFloat(m.hours);
        w.writeU8(m.have);
        w.writeU8(m.need);
    }
    void operator()(const ZoneStates& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ZoneStates));
        w.writeU16(m.hostLevel);
        w.writeU32(m.hours);
        const auto n = (std::min)(m.zones.size(), kMaxZonesPerMessage);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.zones[i].zone);
            w.writeU16(m.zones[i].level);
            w.writeU32(m.zones[i].detach);
            w.writeU32(m.zones[i].attach);
            w.writeU32(m.zones[i].reset);
        }
    }
    void operator()(const PlaceStates& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlaceStates));
        const auto n = (std::min)(m.places.size(), kMaxPlacesPerMessage);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.places[i].location);
            w.writeU8(m.places[i].cleared ? 1 : 0);
        }
    }
    void operator()(const NpcLoot& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::NpcLoot));
        w.writeU32(m.actor);
        const auto n = (std::min)(m.items.size(), kMaxContainerItems);
        w.writeU16(static_cast<std::uint16_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.items[i].item);
            w.writeU32(static_cast<std::uint32_t>(m.items[i].count));
            const auto mods = (std::min)(m.items[i].mods.size(), kMaxModsPerItem);
            w.writeU8(static_cast<std::uint8_t>(mods));
            for (std::size_t j = 0; j < mods; ++j) w.writeU32(m.items[i].mods[j]);
        }
    }
    void operator()(const ActorFate& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ActorFate));
        w.writeU8(m.player);
        w.writeU32(m.actor);
        w.writeU8(static_cast<std::uint8_t>((m.dead ? 1 : 0) | (m.party ? 2 : 0)));
    }
    void operator()(const Stewards& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Stewards));
        const auto n = (std::min)(m.who.size(), static_cast<std::size_t>(kMaxPlayers));
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU8(m.who[i].player);
            w.writeU8(m.who[i].steward);
        }
    }
    void operator()(const NpcClaim& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::NpcClaim));
        w.writeU32(m.refForm);
        w.writeU32(m.baseForm);
    }
    void operator()(const MapMarkers& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::MapMarkers));
        w.writeU8(m.player);
        const auto n = std::min(m.markers.size(), kMaxMarkersPerMessage);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.markers[i].ref);
            w.writeU8(m.markers[i].flags);
        }
    }
    void operator()(const PlayerLife& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerLife));
        w.writeU8(m.player);
        w.writeU8(m.down ? 1 : 0);
    }
    void operator()(const StimpakRequest& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::StimpakRequest));
        w.writeU8(m.target);
    }
    void operator()(const StimpakUsed& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::StimpakUsed));
        w.writeU8(m.target);
        w.writeU8(m.by);
        w.writeU8(m.revived ? 1 : 0);
    }
    void operator()(const RespawnRequest&) { w.writeU8(static_cast<std::uint8_t>(MsgType::RespawnRequest)); }
    void operator()(const CatchUp&) { w.writeU8(static_cast<std::uint8_t>(MsgType::CatchUp)); }
    void operator()(const HazardSpawn& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::HazardSpawn));
        w.writeU8(m.player);
        w.writeU16(m.number);
        w.writeU32(m.base);
        w.writeU32(m.area);
        w.writeFloat(m.pos.x);
        w.writeFloat(m.pos.y);
        w.writeFloat(m.pos.z);
        w.writeFloat(m.radius);
        w.writeFloat(m.lifetime);
    }
    void operator()(const Thrown& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Thrown));
        w.writeU8(m.player);
        w.writeU16(m.number);
        w.writeU8(static_cast<std::uint8_t>(m.phase));
        w.writeU32(m.weapon);
        w.writeU32(m.projectile);
        w.writeU32(m.explosion);
        for (const Vec3* v : {&m.pos, &m.angle, &m.vel}) {
            w.writeFloat(v->x);
            w.writeFloat(v->y);
            w.writeFloat(v->z);
        }
    }
    void operator()(const WorkshopChange& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::WorkshopChange));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.what));
        w.writeU8(m.maker);
        w.writeU32(m.ref);
        w.writeU32(m.base);
        w.writeFloat(m.pos.x);
        w.writeFloat(m.pos.y);
        w.writeFloat(m.pos.z);
        w.writeFloat(m.angle.x);
        w.writeFloat(m.angle.y);
        w.writeFloat(m.angle.z);
        w.writeU16(m.scale);
        w.writeU32(m.workshop);
    }
    void operator()(const PartyRespawn& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PartyRespawn));
        w.writeU8(m.player);
        w.writeU32(m.place);
        w.writeU16(m.number);
    }
    void operator()(const PlayerArea& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerArea));
        w.writeU8(m.player);
        w.writeU32(m.area);
    }
    void operator()(const Destruction& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Destruction));
        w.writeU8(m.player);
        w.writeU32(m.ref);
        w.writeU8(m.stage);
    }
    void operator()(const ContainerContents& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ContainerContents));
        w.writeU8(m.from);
        w.writeU32(m.container);
        const auto n = (std::min)(m.items.size(), kMaxContainerItems);
        w.writeU16(static_cast<std::uint16_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.items[i].item);
            w.writeU32(static_cast<std::uint32_t>(m.items[i].count));
            const auto mods = (std::min)(m.items[i].mods.size(), kMaxModsPerItem);
            w.writeU8(static_cast<std::uint8_t>(mods));
            for (std::size_t j = 0; j < mods; ++j) w.writeU32(m.items[i].mods[j]);
        }
    }
    void operator()(const Collected& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Collected));
        w.writeU8(m.player);
        w.writeU32(m.item);
        w.writeU32(m.ref);
    }
    void operator()(const RadioLine& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::RadioLine));
        w.writeU32(m.scene);
        w.writeU32(m.topic);
        w.writeU32(m.info);
        w.writeU16(m.phase);
        w.writeU16(m.liveMs);
    }
    void operator()(const PartyScaling& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PartyScaling));
        w.writeU16(m.healthStep);
        w.writeU16(m.damageStep);
        w.writeU16(m.legendaryStep);
        w.writeU16(m.rangeMeters);
    }
    void operator()(const KillXp& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::KillXp));
        w.writeU8(m.player);
        w.writeU32(m.actor);
        w.writeU16(m.xp);
    }
    void operator()(const QuestReward& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::QuestReward));
        w.writeU8(m.player);
        w.writeU32(m.item);
        w.writeU32(m.count);
        w.writeU32(m.quest);
    }
    void operator()(const NpcGear& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::NpcGear));
        w.writeU32(m.npc);
        const auto n = std::min(m.items.size(), kMaxEquipped);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            const auto& it = m.items[i];
            w.writeU32(it.form);
            const auto k = std::min(it.mods.size(), kMaxModsPerItem);
            w.writeU8(static_cast<std::uint8_t>(k));
            for (std::size_t j = 0; j < k; ++j) w.writeU32(it.mods[j]);
        }
    }
    void operator()(const Encounter& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Encounter));
        w.writeU32(m.quest);
        w.writeU32(m.trigger);
        w.writeU8(m.running ? 1 : 0);
        const auto n = std::min(m.roles.size(), kMaxEncounterRoles);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.roles[i].alias);
            w.writeU16(m.roles[i].index);
            w.writeU32(m.roles[i].ref);
        }
    }
    void operator()(const QuestProgress& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::QuestProgress));
        w.writeU8(m.player);
        w.writeU32(m.quest);
        w.writeU8(static_cast<std::uint8_t>(m.what));
        w.writeU16(m.value);
        w.writeU8(m.late ? 1 : 0);
    }
    void operator()(const OpenState& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::OpenState));
        w.writeU8(m.player);
        w.writeU32(m.ref);
        w.writeU8(m.open ? 1 : 0);
    }
    void operator()(const PlayerStatus& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerStatus));
        w.writeU8(m.player);
        w.writeU8(m.crippled);
        w.writeU16(m.rads);
        const auto list = [&](const std::vector<std::uint32_t>& forms, std::size_t most) {
            const auto n = std::min(forms.size(), most);
            w.writeU8(static_cast<std::uint8_t>(n));
            for (std::size_t i = 0; i < n; ++i) w.writeU32(forms[i]);
        };
        list(m.addictions, kMaxStatusForms);
        list(m.illnesses, kMaxStatusForms);
        list(m.perks, kMaxStatusPerks);
    }
    void operator()(const CombatFx& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::CombatFx));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        w.writeU32(m.form);
        w.writeU32(m.target);
        w.writeFloat(m.pos.x);
        w.writeFloat(m.pos.y);
        w.writeFloat(m.pos.z);
        w.writeFloat(m.dir.x);
        w.writeFloat(m.dir.y);
        w.writeFloat(m.dir.z);
        w.writeFloat(m.amount);
        const auto n = std::min(m.extra.size(), kMaxCombatFxExtra);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) w.writeU32(m.extra[i]);
    }
    void operator()(const PlayerFx& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PlayerFx));
        w.writeU8(m.player);
        w.writeU8(m.light ? 1 : 0);
        w.writeFloat(m.slow);
        const auto n = std::min(m.chems.size(), kMaxFxChems);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) w.writeU32(m.chems[i]);
    }
    void operator()(const SuitWear& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::SuitWear));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>((m.inSuit ? 1 : 0) | (m.jet ? 2 : 0)));
        w.writeU8(m.core);
        const auto n = std::min(m.pieces.size(), kMaxSuitPieces);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) w.writeU32(m.pieces[i]);
    }
    void operator()(const Paper& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Paper));
        w.writeU8(m.player);
        w.writeU32(m.item);
        w.writeU32(m.ref);
        w.writeU8(static_cast<std::uint8_t>(m.what));
    }
    void operator()(const LimbsOff& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::LimbsOff));
        w.writeU8(m.player);
        w.writeU32(m.actor);
        w.writeU32(m.limbs);
    }
    void operator()(const AllyEvent& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::AllyEvent));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        w.writeU32(m.actor);
        w.writeU32(m.a);
        w.writeU32(m.b);
        w.writeU8(m.value);
        const auto n = std::min(m.items.size(), kMaxAllyItems);
        w.writeU16(static_cast<std::uint16_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU32(m.items[i].item);
            w.writeU32(static_cast<std::uint32_t>(m.items[i].count));
        }
    }
    void operator()(const Mutation& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Mutation));
        w.writeU32(m.actor);
        w.writeU32(m.spell);
    }
    void operator()(const CampaignMark& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::CampaignMark));
        w.writeU64(m.campaign);
        w.writeU32(m.serial);
        w.writeU8(m.saved ? 1 : 0);
        w.writeString(std::string_view(m.hostName).substr(0, 32));
    }
    void entries(MsgType type, const std::vector<StateEntry>& list) {
        w.writeU8(static_cast<std::uint8_t>(type));
        const auto n = std::min(list.size(), kMaxStateEntries);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            w.writeU8(static_cast<std::uint8_t>(list[i].kind));
            w.writeU32(list[i].ref);
            w.writeU16(list[i].value);
        }
    }
    void operator()(const StateCheck& m) { entries(MsgType::StateCheck, m.entries); }
    void operator()(const StateFix& m) { entries(MsgType::StateFix, m.entries); }
    void operator()(const Trade& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Trade));
        w.writeU8(m.from);
        w.writeU8(m.to);
        w.writeU8(static_cast<std::uint8_t>(m.step));
        w.writeU16(m.revision);
        w.writeU16(m.seen);
        for (const auto* list : {&m.items, &m.gives}) {
            const auto n = (std::min)(list->size(), kMaxTradeItems);
            w.writeU16(static_cast<std::uint16_t>(n));
            for (std::size_t i = 0; i < n; ++i) {
                const auto& it = (*list)[i];
                w.writeU32(it.item);
                w.writeU32(static_cast<std::uint32_t>(it.count));
                const auto mods = (std::min)(it.mods.size(), kMaxModsPerItem);
                w.writeU8(static_cast<std::uint8_t>(mods));
                for (std::size_t j = 0; j < mods; ++j) w.writeU32(it.mods[j]);
            }
        }
    }
    void operator()(const PartyPing& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PartyPing));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        w.writeU32(m.ref);
        w.writeU32(m.area);
        w.writeFloat(m.pos.x);
        w.writeFloat(m.pos.y);
        w.writeFloat(m.pos.z);
    }
    void operator()(const PartyVote& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::PartyVote));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.step));
        w.writeU32(m.id);
        w.writeU32(m.quest);
        w.writeU16(m.stage);
        w.writeU8(m.value);
        w.writeU8(m.yes);
        w.writeU8(m.no);
        w.writeU16(m.seconds);
        w.writeU8(m.tie ? 1 : 0);
    }
    void operator()(const LockState& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::LockState));
        w.writeU8(m.player);
        w.writeU32(m.ref);
        w.writeU8(m.locked ? 1 : 0);
    }
    void operator()(const FactionState& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::FactionState));
        w.writeU8(m.player);
        w.writeU32(m.faction);
        w.writeU32(m.other);
        w.writeU8(m.flags);
        w.writeU32(m.violent);
        w.writeU32(m.nonViolent);
        w.writeU8(m.reaction);
    }
    void operator()(const StoryEvent& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::StoryEvent));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        w.writeU32(m.a);
        w.writeU32(m.b);
        w.writeFloat(m.value);
    }
    void operator()(const WorldSwitch& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::WorldSwitch));
        w.writeU8(m.player);
        w.writeU32(m.ref);
        w.writeU32(m.base);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        w.writeU8(m.value);
    }
    void operator()(const SettlementFact& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::SettlementFact));
        w.writeU8(m.player);
        w.writeU8(static_cast<std::uint8_t>(m.kind));
        for (const FactRef* f : {&m.subject, &m.x, &m.y}) {
            w.writeU8(f->maker);
            w.writeU32(f->ref);
        }
        w.writeU32(m.a);
        w.writeFloat(m.value);
    }
    void operator()(const TriggerEnter& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::TriggerEnter));
        w.writeU8(m.player);
        w.writeU32(m.trigger);
        w.writeU8(m.slot);
    }
    void operator()(const ContainerChange& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::ContainerChange));
        w.writeU8(m.player);
        w.writeU32(m.container);
        w.writeU32(m.item);
        w.writeU32(static_cast<std::uint32_t>(m.count));
    }
    void operator()(const Shots& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Shots));
        const auto shots = std::min(m.shots.size(), kMaxBatchShots);
        const auto impacts = std::min(m.impacts.size(), kMaxBatchShots);
        w.writeU8(static_cast<std::uint8_t>(shots));
        w.writeU8(static_cast<std::uint8_t>(impacts));
        for (std::size_t i = 0; i < shots; ++i) {
            const auto& s = m.shots[i];
            w.writeU32(s.shooter);
            w.writeU32(s.tick);
            w.writeU16(s.seq);
            w.writeU32(s.weapon);
            w.writeU32(s.ammo);
            w.writeU32(s.projectile);
            w.writeFloat(s.origin.x);
            w.writeFloat(s.origin.y);
            w.writeFloat(s.origin.z);
            // A direction is aimed with: 16 bits a part is a few millimetres at 100 m.
            w.writeQuantized(s.dir.x, -1.0f, 1.0f, 16);
            w.writeQuantized(s.dir.y, -1.0f, 1.0f, 16);
            w.writeQuantized(s.dir.z, -1.0f, 1.0f, 16);
            w.writeFloat(s.speed);
        }
        for (std::size_t i = 0; i < impacts; ++i) {
            const auto& h = m.impacts[i];
            w.writeU32(h.shooter);
            w.writeU16(h.seq);
            w.writeU8(h.index);
            w.writeU32(h.target);
            w.writeFloat(h.point.x);
            w.writeFloat(h.point.y);
            w.writeFloat(h.point.z);
            w.writeQuantized(h.normal.x, -1.0f, 1.0f, 10);
            w.writeQuantized(h.normal.y, -1.0f, 1.0f, 10);
            w.writeQuantized(h.normal.z, -1.0f, 1.0f, 10);
        }
    }
    void operator()(const AnimEvent& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::AnimEvent));
        w.writeU32(m.actor);
        w.writeString(m.name.substr(0, kMaxAnimEventName));
        w.writeU32(m.tick);
        w.writeU16(m.seq);
    }
    void operator()(const Appearance& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Appearance));
        w.writeU32(m.avatar);
        w.writeBool(m.female);
        w.writeU32(m.race);
        const auto hp = std::min(m.headParts.size(), kMaxHeadParts);
        w.writeU8(static_cast<std::uint8_t>(hp));
        for (std::size_t i = 0; i < hp; ++i) w.writeU32(m.headParts[i]);
        w.writeU32(m.hairColor);
        w.writeU32(m.facialHairColor);
        w.writeU32(m.faceDetails);
        for (float f : m.morphWeight) w.writeFloat(f);
        w.writeFloat(m.height);
        const auto rs = std::min(m.regionSliders.size(), kMaxRegionSliders);
        w.writeU8(static_cast<std::uint8_t>(rs));
        for (std::size_t i = 0; i < rs; ++i) w.writeFloat(m.regionSliders[i]);
        const auto ms = std::min(m.morphSliders.size(), kMaxMorphSliders);
        w.writeU16(static_cast<std::uint16_t>(ms));
        for (std::size_t i = 0; i < ms; ++i) {
            w.writeU32(m.morphSliders[i].first);
            w.writeFloat(m.morphSliders[i].second);
        }
        const auto bs = std::min(m.boneSliders.size(), kMaxBoneSliders);
        w.writeU8(static_cast<std::uint8_t>(bs));
        for (std::size_t i = 0; i < bs; ++i) {
            w.writeU32(m.boneSliders[i].key);
            for (float f : m.boneSliders[i].t) w.writeFloat(f);
        }
        for (auto c : m.bodyTint) w.writeU8(c);
        const auto tn = std::min(m.tints.size(), kMaxTintLayers);
        w.writeU8(static_cast<std::uint8_t>(tn));
        for (std::size_t i = 0; i < tn; ++i) {
            const auto& t = m.tints[i];
            w.writeU8(t.type);
            w.writeU16(t.id);
            w.writeU8(t.value);
            w.writeU32(t.color);
            w.writeU16(t.swatch);
        }
    }
    void operator()(const Equipment& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Equipment));
        w.writeU32(m.avatar);
        const auto n = std::min(m.items.size(), kMaxEquipped);
        w.writeU8(static_cast<std::uint8_t>(n));
        for (std::size_t i = 0; i < n; ++i) {
            const auto& it = m.items[i];
            w.writeU32(it.form);
            const auto k = std::min(it.mods.size(), kMaxModsPerItem);
            w.writeU8(static_cast<std::uint8_t>(k));
            for (std::size_t j = 0; j < k; ++j) w.writeU32(it.mods[j]);
        }
    }
};

}  // namespace

std::vector<std::uint8_t> encode(const Message& msg) {
    BitWriter w;
    std::visit(Encoder{w}, msg);
    return w.finish();
}

std::optional<Message> decode(const std::vector<std::uint8_t>& bytes) {
    BitReader r(bytes);
    const auto type = static_cast<MsgType>(r.readU8());
    std::optional<Message> out;
    switch (type) {
        case MsgType::Hello: {
            Hello m;
            m.protocol = r.readU16();
            m.gameVersion = r.readString();
            m.modVersion = r.readString();
            m.loadOrderHash = r.readU64();
            m.name = r.readString();
            m.session = r.readU64();
            m.key = r.readU64();
            m.was = r.readU8();
            m.resume = r.readBool();
            m.listenPort = r.readU16();
            m.dlc = r.readU8();
            out = m;
            break;
        }
        case MsgType::Succession: {
            Succession m;
            m.heir = r.readU8();
            m.address = r.readString();
            if (m.address.size() > 128) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::HostHandover: {
            HostHandover m;
            m.heir = r.readU8();
            m.address = r.readString();
            if (m.address.size() > 128) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::HandoverState: {
            HandoverState m;
            m.backup = r.readU32();
            m.part = r.readU16();
            m.parts = r.readU16();
            const std::size_t n = r.readU16();
            if (n > kHandoverPartBytes || !m.parts || m.parts > kMaxHandoverParts || m.part >= m.parts) return std::nullopt;
            m.bytes.resize(n);
            for (auto& b : m.bytes) b = r.readU8();
            out = m;
            break;
        }
        case MsgType::Welcome: {
            Welcome m;
            m.yourId = r.readU8();
            m.yourAvatar = r.readU32();
            m.hostTick = r.readU32();
            m.difficulty = static_cast<std::uint8_t>(r.readBits(3));
            if (m.difficulty > kDifficultySurvival) return std::nullopt;
            const auto n = r.readU8();
            if (n > kMaxPlayers) return std::nullopt;
            for (int i = 0; i < n; ++i) m.players.push_back(getPlayerInfo(r));
            m.hostId = r.readU8();
            m.session = r.readU64();
            m.key = r.readU64();
            m.resumed = r.readBool();
            if (m.hostId >= kMaxPlayers) return std::nullopt;
            m.dlc = r.readU8();
            m.dlcRule = static_cast<std::uint8_t>(r.readBits(2));
            if (m.dlcRule > 2) return std::nullopt;
            const auto plugins = r.readU16();
            if (plugins > kMaxPlugins) return std::nullopt;
            for (int i = 0; i < plugins && !r.overflowed(); ++i) {
                PluginEntry p;
                p.light = r.readBits(1) != 0;
                p.index = static_cast<std::uint16_t>(r.readBits(12));
                p.name = r.readString();
                if (p.name.size() > kMaxPluginName || (!p.light && p.index > 0xFD)) return std::nullopt;
                m.plugins.push_back(std::move(p));
            }
            out = m;
            break;
        }
        case MsgType::Reject: {
            Reject m;
            m.reason = static_cast<RejectReason>(r.readU8());
            m.detail = r.readString();
            out = m;
            break;
        }
        case MsgType::PlayerJoined: {
            PlayerJoined m;
            m.player = getPlayerInfo(r);
            m.avatar = r.readU32();
            out = m;
            break;
        }
        case MsgType::PlayerLeft: out = PlayerLeft{r.readU8()}; break;
        case MsgType::Heartbeat: out = Heartbeat{r.readU32()}; break;
        case MsgType::Ping: {
            Ping m;
            m.seq = r.readU32();
            m.sentMs = r.readU32();
            out = m;
            break;
        }
        case MsgType::Pong: {
            Pong m;
            m.seq = r.readU32();
            m.sentMs = r.readU32();
            out = m;
            break;
        }
        case MsgType::ActorSnapshot: out = ActorSnapshot{getActorState(r)}; break;
        case MsgType::OwnershipChange: {
            OwnershipChange m;
            m.id = r.readU32();
            m.owner = r.readU8();
            out = m;
            break;
        }
        case MsgType::InteractRequest: {
            InteractRequest m;
            m.requestId = r.readU16();
            m.refForm = r.readU32();
            m.action = static_cast<InteractAction>(r.readU8());
            m.itemForm = r.readU32();
            m.count = r.readU16();
            out = m;
            break;
        }
        case MsgType::InteractResult: {
            InteractResult m;
            m.requestId = r.readU16();
            m.refForm = r.readU32();
            m.action = static_cast<InteractAction>(r.readU8());
            m.by = r.readU8();
            m.accepted = r.readBool();
            out = m;
            break;
        }
        case MsgType::HitEvent: {
            HitEvent m;
            m.attacker = r.readU32();
            m.target = r.readU32();
            m.weaponForm = r.readU32();
            m.limb = r.readU8();
            m.damage = r.readFloat();
            out = m;
            break;
        }
        case MsgType::Chat: {
            Chat m;
            m.from = r.readU8();
            m.text = r.readString();
            if (m.text.size() > kMaxChat) m.text.resize(kMaxChat);
            out = m;
            break;
        }
        case MsgType::NpcSpawn: {
            NpcSpawn m;
            m.id = r.readU32();
            m.refForm = r.readU32();
            m.baseForm = r.readU32();
            out = m;
            break;
        }
        case MsgType::NpcGone: {
            NpcGone m;
            m.id = r.readU32();
            out = m;
            break;
        }
        case MsgType::SnapshotBatch: {
            SnapshotBatch m;
            const std::size_t n = r.readU8();
            if (n > kMaxBatchStates) return std::nullopt;
            for (std::size_t i = 0; i < n && !r.overflowed(); ++i) m.states.push_back(getActorState(r));
            out = std::move(m);
            break;
        }
        case MsgType::ObjectMoves:
        case MsgType::ObjectRest: {
            std::vector<ObjectState> objects;
            const std::size_t n = r.readU8();
            if (n > kMaxBatchObjects) return std::nullopt;
            for (std::size_t i = 0; i < n && !r.overflowed(); ++i) {
                ObjectState o;
                o.owner = r.readU8();
                o.ref = r.readU32();
                o.base = r.readU32();
                o.pos.x = r.readFloat();
                o.pos.y = r.readFloat();
                o.pos.z = r.readFloat();
                o.angle.x = r.readQuantized(0.0f, kTwoPi, 14);
                o.angle.y = r.readQuantized(0.0f, kTwoPi, 14);
                o.angle.z = r.readQuantized(0.0f, kTwoPi, 14);
                o.vel.x = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
                o.vel.y = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
                o.vel.z = r.readQuantized(-kMaxSpeed, kMaxSpeed, 14);
                o.count = r.readU16();
                o.itemOf = r.readU8();
                if (!std::isfinite(o.pos.x) || !std::isfinite(o.pos.y) || !std::isfinite(o.pos.z)) return std::nullopt;
                objects.push_back(o);
            }
            if (type == MsgType::ObjectMoves) out = ObjectMoves{std::move(objects)};
            else out = ObjectRest{std::move(objects)};
            break;
        }
        case MsgType::ObjectGone: {
            ObjectGone m;
            m.owner = r.readU8();
            m.ref = r.readU32();
            out = m;
            break;
        }
        case MsgType::WorldState: {
            WorldState m;
            m.weather = r.readU32();
            m.gameHour = r.readFloat();
            m.timeScale = r.readFloat();
            m.daysPassed = r.readFloat();
            m.year = r.readU16();
            m.month = r.readU8();
            m.day = r.readU8();
            m.region = r.readU32();
            m.skyAgeSec = r.readU16();
            if (!std::isfinite(m.gameHour) || !std::isfinite(m.timeScale) || !std::isfinite(m.daysPassed)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::TimeSkip: {
            TimeSkip m;
            m.player = r.readU8();
            m.phase = static_cast<TimeSkipPhase>(r.readU8());
            m.hours = r.readFloat();
            m.have = r.readU8();
            m.need = r.readU8();
            if (!validTimeSkip(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::ZoneStates: {
            ZoneStates m;
            m.hostLevel = r.readU16();
            m.hours = r.readU32();
            const std::size_t n = r.readU8();
            if (n > kMaxZonesPerMessage) return std::nullopt;
            m.zones.resize(n);
            for (auto& z : m.zones) {
                z.zone = r.readU32();
                z.level = r.readU16();
                z.detach = r.readU32();
                z.attach = r.readU32();
                z.reset = r.readU32();
            }
            out = std::move(m);
            break;
        }
        case MsgType::PlaceStates: {
            PlaceStates m;
            const std::size_t n = r.readU8();
            if (n > kMaxPlacesPerMessage) return std::nullopt;
            m.places.resize(n);
            for (auto& p : m.places) {
                p.location = r.readU32();
                p.cleared = r.readU8() != 0;
            }
            out = std::move(m);
            break;
        }
        case MsgType::NpcLoot: {
            NpcLoot m;
            m.actor = r.readU32();
            const auto n = r.readU16();
            if (n > kMaxContainerItems) return std::nullopt;
            for (std::uint16_t i = 0; i < n && !r.overflowed(); ++i) {
                ContainerItem it;
                it.item = r.readU32();
                it.count = static_cast<std::int32_t>(r.readU32());
                const auto mods = r.readU8();
                if (mods > kMaxModsPerItem) return std::nullopt;
                for (std::uint8_t j = 0; j < mods && !r.overflowed(); ++j) it.mods.push_back(r.readU32());
                m.items.push_back(it);
            }
            out = std::move(m);
            break;
        }
        case MsgType::ActorFate: {
            ActorFate m;
            m.player = r.readU8();
            m.actor = r.readU32();
            const auto bits = r.readU8();
            m.dead = (bits & 1) != 0;
            m.party = (bits & 2) != 0;
            out = m;
            break;
        }
        case MsgType::Stewards: {
            Stewards m;
            const std::size_t n = r.readU8();
            if (n > static_cast<std::size_t>(kMaxPlayers)) return std::nullopt;
            m.who.resize(n);
            for (auto& s : m.who) {
                s.player = r.readU8();
                s.steward = r.readU8();
            }
            out = std::move(m);
            break;
        }
        case MsgType::NpcClaim: {
            NpcClaim m;
            m.refForm = r.readU32();
            m.baseForm = r.readU32();
            out = m;
            break;
        }
        case MsgType::MapMarkers: {
            MapMarkers m;
            m.player = r.readU8();
            const std::size_t n = r.readU8();
            if (n > kMaxMarkersPerMessage) return std::nullopt;
            m.markers.resize(n);
            for (auto& k : m.markers) {
                k.ref = r.readU32();
                k.flags = r.readU8();
            }
            out = m;
            break;
        }
        case MsgType::PlayerLife: {
            PlayerLife m;
            m.player = r.readU8();
            m.down = r.readU8() != 0;
            out = m;
            break;
        }
        case MsgType::StimpakRequest: {
            StimpakRequest m;
            m.target = r.readU8();
            out = m;
            break;
        }
        case MsgType::StimpakUsed: {
            StimpakUsed m;
            m.target = r.readU8();
            m.by = r.readU8();
            m.revived = r.readU8() != 0;
            out = m;
            break;
        }
        case MsgType::RespawnRequest: {
            out = RespawnRequest{};
            break;
        }
        case MsgType::CatchUp: {
            out = CatchUp{};
            break;
        }
        case MsgType::HazardSpawn: {
            HazardSpawn m;
            m.player = r.readU8();
            m.number = r.readU16();
            m.base = r.readU32();
            m.area = r.readU32();
            m.pos.x = r.readFloat();
            m.pos.y = r.readFloat();
            m.pos.z = r.readFloat();
            m.radius = r.readFloat();
            m.lifetime = r.readFloat();
            if (!validHazard(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::Thrown: {
            Thrown m;
            m.player = r.readU8();
            m.number = r.readU16();
            m.phase = static_cast<ThrowPhase>(r.readU8());
            m.weapon = r.readU32();
            m.projectile = r.readU32();
            m.explosion = r.readU32();
            for (Vec3* v : {&m.pos, &m.angle, &m.vel}) {
                v->x = r.readFloat();
                v->y = r.readFloat();
                v->z = r.readFloat();
            }
            if (!validThrowPhase(m.phase)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::WorkshopChange: {
            WorkshopChange m;
            m.player = r.readU8();
            m.what = static_cast<BuildChange>(r.readU8());
            m.maker = r.readU8();
            m.ref = r.readU32();
            m.base = r.readU32();
            m.pos.x = r.readFloat();
            m.pos.y = r.readFloat();
            m.pos.z = r.readFloat();
            m.angle.x = r.readFloat();
            m.angle.y = r.readFloat();
            m.angle.z = r.readFloat();
            m.scale = r.readU16();
            m.workshop = r.readU32();
            if (!validBuildChange(m.what)) return std::nullopt;
            for (const float f : {m.pos.x, m.pos.y, m.pos.z, m.angle.x, m.angle.y, m.angle.z})
                if (!std::isfinite(f)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::PartyRespawn: {
            PartyRespawn m;
            m.player = r.readU8();
            m.place = r.readU32();
            m.number = r.readU16();
            out = m;
            break;
        }
        case MsgType::PlayerArea: {
            PlayerArea m;
            m.player = r.readU8();
            m.area = r.readU32();
            out = m;
            break;
        }
        case MsgType::Destruction: {
            Destruction m;
            m.player = r.readU8();
            m.ref = r.readU32();
            m.stage = r.readU8();
            out = m;
            break;
        }
        case MsgType::ContainerContents: {
            ContainerContents m;
            m.from = r.readU8();
            m.container = r.readU32();
            const auto n = r.readU16();
            if (n > kMaxContainerItems) return std::nullopt;
            for (std::uint16_t i = 0; i < n && !r.overflowed(); ++i) {
                ContainerItem it;
                it.item = r.readU32();
                it.count = static_cast<std::int32_t>(r.readU32());
                const auto mods = r.readU8();
                if (mods > kMaxModsPerItem) return std::nullopt;
                for (std::uint8_t j = 0; j < mods && !r.overflowed(); ++j) it.mods.push_back(r.readU32());
                m.items.push_back(it);
            }
            out = std::move(m);
            break;
        }
        case MsgType::Collected: {
            Collected m;
            m.player = r.readU8();
            m.item = r.readU32();
            m.ref = r.readU32();
            out = m;
            break;
        }
        case MsgType::RadioLine: {
            RadioLine m;
            m.scene = r.readU32();
            m.topic = r.readU32();
            m.info = r.readU32();
            m.phase = r.readU16();
            m.liveMs = r.readU16();
            out = m;
            break;
        }
        case MsgType::PartyScaling: {
            PartyScaling m;
            m.healthStep = r.readU16();
            m.damageStep = r.readU16();
            m.legendaryStep = r.readU16();
            m.rangeMeters = r.readU16();
            out = m;
            break;
        }
        case MsgType::KillXp: {
            KillXp m;
            m.player = r.readU8();
            m.actor = r.readU32();
            m.xp = r.readU16();
            out = m;
            break;
        }
        case MsgType::QuestReward: {
            QuestReward m;
            m.player = r.readU8();
            m.item = r.readU32();
            m.count = r.readU32();
            m.quest = r.readU32();
            if (!validQuestReward(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::NpcGear: {
            NpcGear m;
            m.npc = r.readU32();
            const auto n = r.readU8();
            if (n > kMaxEquipped) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) {
                EquippedItem it;
                it.form = r.readU32();
                const auto k = r.readU8();
                if (k > kMaxModsPerItem) return std::nullopt;
                for (int j = 0; j < k && !r.overflowed(); ++j) it.mods.push_back(r.readU32());
                m.items.push_back(std::move(it));
            }
            out = std::move(m);
            break;
        }
        case MsgType::Encounter: {
            Encounter m;
            m.quest = r.readU32();
            m.trigger = r.readU32();
            m.running = r.readU8() != 0;
            const auto n = r.readU8();
            if (n > kMaxEncounterRoles) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) {
                EncounterRole role;
                role.alias = r.readU32();
                role.index = r.readU16();
                role.ref = r.readU32();
                m.roles.push_back(role);
            }
            out = std::move(m);
            break;
        }
        case MsgType::QuestProgress: {
            QuestProgress m;
            m.player = r.readU8();
            m.quest = r.readU32();
            m.what = static_cast<QuestChange>(r.readU8());
            m.value = r.readU16();
            m.late = r.readU8() != 0;
            if (!validQuestChange(m.what)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::OpenState: {
            OpenState m;
            m.player = r.readU8();
            m.ref = r.readU32();
            m.open = r.readU8() != 0;
            out = m;
            break;
        }
        case MsgType::PlayerStatus: {
            PlayerStatus m;
            m.player = r.readU8();
            m.crippled = r.readU8();
            m.rads = r.readU16();
            const auto list = [&](std::vector<std::uint32_t>& forms, std::size_t most) {
                const auto n = r.readU8();
                if (n > most) return false;
                for (int i = 0; i < n && !r.overflowed(); ++i) forms.push_back(r.readU32());
                return true;
            };
            if (!list(m.addictions, kMaxStatusForms) || !list(m.illnesses, kMaxStatusForms) || !list(m.perks, kMaxStatusPerks))
                return std::nullopt;
            out = std::move(m);
            break;
        }
        case MsgType::CombatFx: {
            CombatFx m;
            m.player = r.readU8();
            m.kind = static_cast<CombatFxKind>(r.readU8());
            m.form = r.readU32();
            m.target = r.readU32();
            m.pos.x = r.readFloat();
            m.pos.y = r.readFloat();
            m.pos.z = r.readFloat();
            m.dir.x = r.readFloat();
            m.dir.y = r.readFloat();
            m.dir.z = r.readFloat();
            m.amount = r.readFloat();
            const auto n = r.readU8();
            if (n > kMaxCombatFxExtra) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) m.extra.push_back(r.readU32());
            out = std::move(m);
            break;
        }
        case MsgType::PlayerFx: {
            PlayerFx m;
            m.player = r.readU8();
            m.light = r.readU8() != 0;
            m.slow = r.readFloat();
            const auto n = r.readU8();
            if (n > kMaxFxChems) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) m.chems.push_back(r.readU32());
            out = std::move(m);
            break;
        }
        case MsgType::SuitWear: {
            SuitWear m;
            m.player = r.readU8();
            const auto bits = r.readU8();
            if (bits > 3) return std::nullopt;
            m.inSuit = (bits & 1) != 0;
            m.jet = (bits & 2) != 0;
            m.core = r.readU8();
            const auto n = r.readU8();
            if (n > kMaxSuitPieces) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) m.pieces.push_back(r.readU32());
            out = std::move(m);
            break;
        }
        case MsgType::Paper: {
            Paper m;
            m.player = r.readU8();
            m.item = r.readU32();
            m.ref = r.readU32();
            const auto what = r.readU8();
            if (what > static_cast<std::uint8_t>(PaperWhat::Read)) return std::nullopt;
            m.what = static_cast<PaperWhat>(what);
            out = m;
            break;
        }
        case MsgType::LimbsOff: {
            LimbsOff m;
            m.player = r.readU8();
            m.actor = r.readU32();
            m.limbs = r.readU32();
            out = m;
            break;
        }
        case MsgType::Mutation: {
            Mutation m;
            m.actor = r.readU32();
            m.spell = r.readU32();
            out = m;
            break;
        }
        case MsgType::CampaignMark: {
            CampaignMark m;
            m.campaign = r.readU64();
            m.serial = r.readU32();
            m.saved = r.readU8() != 0;
            m.hostName = r.readString();
            if (m.hostName.size() > 32) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::StateCheck:
        case MsgType::StateFix: {
            std::vector<StateEntry> list;
            const std::size_t n = r.readU8();
            if (n > kMaxStateEntries) return std::nullopt;
            for (std::size_t i = 0; i < n && !r.overflowed(); ++i) {
                StateEntry e;
                e.kind = static_cast<StateKind>(r.readU8());
                e.ref = r.readU32();
                e.value = r.readU16();
                if (!validStateKind(e.kind)) return std::nullopt;
                list.push_back(e);
            }
            if (type == MsgType::StateCheck) out = StateCheck{std::move(list)};
            else out = StateFix{std::move(list)};
            break;
        }
        case MsgType::Trade: {
            Trade m;
            m.from = r.readU8();
            m.to = r.readU8();
            m.step = static_cast<TradeStep>(r.readU8());
            m.revision = r.readU16();
            m.seen = r.readU16();
            for (auto* list : {&m.items, &m.gives}) {
                const auto n = r.readU16();
                if (n > kMaxTradeItems) return std::nullopt;
                for (std::uint16_t i = 0; i < n && !r.overflowed(); ++i) {
                    ContainerItem it;
                    it.item = r.readU32();
                    it.count = static_cast<std::int32_t>(r.readU32());
                    const auto mods = r.readU8();
                    if (mods > kMaxModsPerItem) return std::nullopt;
                    for (std::uint8_t j = 0; j < mods && !r.overflowed(); ++j) it.mods.push_back(r.readU32());
                    list->push_back(std::move(it));
                }
            }
            if (!validTradeStep(m.step)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::PartyPing: {
            PartyPing m;
            m.player = r.readU8();
            m.kind = static_cast<PingKind>(r.readU8());
            m.ref = r.readU32();
            m.area = r.readU32();
            m.pos.x = r.readFloat();
            m.pos.y = r.readFloat();
            m.pos.z = r.readFloat();
            if (!validPingKind(m.kind)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::PartyVote: {
            PartyVote m;
            m.player = r.readU8();
            m.step = static_cast<VoteStep>(r.readU8());
            m.id = r.readU32();
            m.quest = r.readU32();
            m.stage = r.readU16();
            m.value = r.readU8();
            m.yes = r.readU8();
            m.no = r.readU8();
            m.seconds = r.readU16();
            m.tie = r.readU8() != 0;
            if (!validVoteStep(m.step)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::LockState: {
            LockState m;
            m.player = r.readU8();
            m.ref = r.readU32();
            m.locked = r.readU8() != 0;
            out = m;
            break;
        }
        case MsgType::FactionState: {
            FactionState m;
            m.player = r.readU8();
            m.faction = r.readU32();
            m.other = r.readU32();
            m.flags = r.readU8();
            m.violent = r.readU32();
            m.nonViolent = r.readU32();
            m.reaction = r.readU8();
            out = m;
            break;
        }
        case MsgType::StoryEvent: {
            StoryEvent m;
            m.player = r.readU8();
            m.kind = static_cast<StoryKind>(r.readU8());
            m.a = r.readU32();
            m.b = r.readU32();
            m.value = r.readFloat();
            if (!validStoryEvent(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::AllyEvent: {
            AllyEvent m;
            m.player = r.readU8();
            m.kind = static_cast<AllyKind>(r.readU8());
            m.actor = r.readU32();
            m.a = r.readU32();
            m.b = r.readU32();
            m.value = r.readU8();
            const auto n = r.readU16();
            if (n > kMaxAllyItems) return std::nullopt;
            m.items.resize(n);
            for (auto& it : m.items) {
                it.item = r.readU32();
                it.count = static_cast<std::int32_t>(r.readU32());
            }
            if (!validAllyEvent(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::WorldSwitch: {
            WorldSwitch m;
            m.player = r.readU8();
            m.ref = r.readU32();
            m.base = r.readU32();
            m.kind = static_cast<SwitchKind>(r.readU8());
            m.value = r.readU8();
            if (!validWorldSwitch(m)) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::SettlementFact: {
            SettlementFact m;
            m.player = r.readU8();
            m.kind = static_cast<FactKind>(r.readU8());
            for (FactRef* f : {&m.subject, &m.x, &m.y}) {
                f->maker = r.readU8();
                f->ref = r.readU32();
            }
            m.a = r.readU32();
            m.value = r.readFloat();
            if (!std::isfinite(m.value)) return std::nullopt;
            if (m.kind < FactKind::Value || m.kind > FactKind::Link) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::TriggerEnter: {
            TriggerEnter m;
            m.player = r.readU8();
            m.trigger = r.readU32();
            m.slot = r.readU8();
            if (m.slot > 1) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::ContainerChange: {
            ContainerChange m;
            m.player = r.readU8();
            m.container = r.readU32();
            m.item = r.readU32();
            m.count = static_cast<std::int32_t>(r.readU32());
            out = m;
            break;
        }
        case MsgType::Shots: {
            Shots m;
            const std::size_t shots = r.readU8();
            const std::size_t impacts = r.readU8();
            if (shots > kMaxBatchShots || impacts > kMaxBatchShots) return std::nullopt;
            const auto finite = [](const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); };
            for (std::size_t i = 0; i < shots && !r.overflowed(); ++i) {
                Shot s;
                s.shooter = r.readU32();
                s.tick = r.readU32();
                s.seq = r.readU16();
                s.weapon = r.readU32();
                s.ammo = r.readU32();
                s.projectile = r.readU32();
                s.origin.x = r.readFloat();
                s.origin.y = r.readFloat();
                s.origin.z = r.readFloat();
                s.dir.x = r.readQuantized(-1.0f, 1.0f, 16);
                s.dir.y = r.readQuantized(-1.0f, 1.0f, 16);
                s.dir.z = r.readQuantized(-1.0f, 1.0f, 16);
                s.speed = r.readFloat();
                if (!finite(s.origin) || !std::isfinite(s.speed)) return std::nullopt;
                m.shots.push_back(s);
            }
            for (std::size_t i = 0; i < impacts && !r.overflowed(); ++i) {
                ShotImpact h;
                h.shooter = r.readU32();
                h.seq = r.readU16();
                h.index = r.readU8();
                h.target = r.readU32();
                h.point.x = r.readFloat();
                h.point.y = r.readFloat();
                h.point.z = r.readFloat();
                h.normal.x = r.readQuantized(-1.0f, 1.0f, 10);
                h.normal.y = r.readQuantized(-1.0f, 1.0f, 10);
                h.normal.z = r.readQuantized(-1.0f, 1.0f, 10);
                if (!finite(h.point)) return std::nullopt;
                m.impacts.push_back(h);
            }
            out = std::move(m);
            break;
        }
        case MsgType::AnimEvent: {
            AnimEvent m;
            m.actor = r.readU32();
            m.name = r.readString();
            m.tick = r.readU32();
            m.seq = r.readU16();
            if (m.name.empty() || m.name.size() > kMaxAnimEventName) return std::nullopt;
            out = m;
            break;
        }
        case MsgType::Appearance: {
            Appearance m;
            m.avatar = r.readU32();
            m.female = r.readBool();
            m.race = r.readU32();
            const auto hp = r.readU8();
            if (hp > kMaxHeadParts) return std::nullopt;
            for (int i = 0; i < hp; ++i) m.headParts.push_back(r.readU32());
            m.hairColor = r.readU32();
            m.facialHairColor = r.readU32();
            m.faceDetails = r.readU32();
            for (float& f : m.morphWeight) f = r.readFloat();
            m.height = r.readFloat();
            const auto rs = r.readU8();
            if (rs > kMaxRegionSliders) return std::nullopt;
            for (int i = 0; i < rs; ++i) m.regionSliders.push_back(r.readFloat());
            const auto ms = r.readU16();
            if (ms > kMaxMorphSliders) return std::nullopt;
            for (int i = 0; i < ms && !r.overflowed(); ++i) {
                const auto key = r.readU32();
                m.morphSliders.emplace_back(key, r.readFloat());
            }
            const auto bs = r.readU8();
            if (bs > kMaxBoneSliders) return std::nullopt;
            for (int i = 0; i < bs && !r.overflowed(); ++i) {
                BoneSlider b;
                b.key = r.readU32();
                for (float& f : b.t) f = r.readFloat();
                m.boneSliders.push_back(b);
            }
            for (auto& c : m.bodyTint) c = r.readU8();
            const auto tn = r.readU8();
            if (tn > kMaxTintLayers) return std::nullopt;
            for (int i = 0; i < tn && !r.overflowed(); ++i) {
                TintLayer t;
                t.type = r.readU8();
                t.id = r.readU16();
                t.value = r.readU8();
                t.color = r.readU32();
                t.swatch = r.readU16();
                m.tints.push_back(t);
            }
            out = m;
            break;
        }
        case MsgType::Equipment: {
            Equipment m;
            m.avatar = r.readU32();
            const auto n = r.readU8();
            if (n > kMaxEquipped) return std::nullopt;
            for (int i = 0; i < n && !r.overflowed(); ++i) {
                EquippedItem it;
                it.form = r.readU32();
                const auto k = r.readU8();
                if (k > kMaxModsPerItem) return std::nullopt;
                for (int j = 0; j < k; ++j) it.mods.push_back(r.readU32());
                m.items.push_back(std::move(it));
            }
            out = m;
            break;
        }
        default: return std::nullopt;
    }
    if (r.overflowed()) return std::nullopt;
    return out;
}

PlayerStatus tidyStatus(PlayerStatus s, PlayerId player) {
    s.player = player;
    s.crippled &= kLimbAll;
    s.rads = std::min(s.rads, kMaxRads);
    if (s.addictions.size() > kMaxStatusForms) s.addictions.resize(kMaxStatusForms);
    if (s.illnesses.size() > kMaxStatusForms) s.illnesses.resize(kMaxStatusForms);
    if (s.perks.size() > kMaxStatusPerks) s.perks.resize(kMaxStatusPerks);
    return s;
}

bool validCombatFx(const CombatFx& fx) {
    if (fx.kind < CombatFxKind::Stagger || fx.kind > CombatFxKind::WeaponHit) return false;
    for (const float v : {fx.pos.x, fx.pos.y, fx.pos.z, fx.dir.x, fx.dir.y, fx.dir.z, fx.amount})
        if (!std::isfinite(v)) return false;
    if (fx.extra.size() > kMaxCombatFxExtra) return false;
    // A perk that went off names the perk; a hit that set something off names what.
    if (fx.kind == CombatFxKind::Perk && !fx.form) return false;
    if (fx.kind == CombatFxKind::WeaponHit && !fx.form && fx.extra.empty()) return false;
    return true;
}

bool isReliable(const Message& msg) {
    return !std::holds_alternative<ActorSnapshot>(msg) && !std::holds_alternative<Heartbeat>(msg) &&
           !std::holds_alternative<Ping>(msg) && !std::holds_alternative<Pong>(msg) &&
           !std::holds_alternative<SnapshotBatch>(msg) && !std::holds_alternative<ObjectMoves>(msg) &&
           !(std::holds_alternative<AnimEvent>(msg) && std::get<AnimEvent>(msg).fast) &&
           !(std::holds_alternative<Shots>(msg) && std::get<Shots>(msg).fast) &&
           // Where a grenade is in flight comes many times a second; how it ended must arrive.
           !(std::holds_alternative<Thrown>(msg) && std::get<Thrown>(msg).phase == ThrowPhase::Flying);
}

}  // namespace wp
