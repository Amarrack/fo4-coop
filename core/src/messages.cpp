#include "wp/messages.h"

#include <algorithm>
#include <numbers>

#include "wp/bitstream.h"

namespace wp {
namespace {

constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
constexpr float kMaxSpeed = 2048.0f;  // game units per second, generous for sprint + vertibird
constexpr std::size_t kMaxChat = 256;
constexpr float kAnimRange = 1024.0f;  // graph floats are speeds (units/s) or angles; 16 bits gives ~0.03 steps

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
    w.writeBits(static_cast<std::uint32_t>(n), 3);
    for (int i = 0; i < n; ++i) w.writeQuantized(s.anim[i], -kAnimRange, kAnimRange, 16);
    w.writeBool(s.animBools != 0);
    if (s.animBools) w.writeU16(s.animBools);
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
    s.animCount = static_cast<std::uint8_t>(r.readBits(3));
    if (s.animCount > kMaxAnimFloats) s.animCount = kMaxAnimFloats;
    for (int i = 0; i < s.animCount; ++i) s.anim[i] = r.readQuantized(-kAnimRange, kAnimRange, 16);
    if (r.readBool()) s.animBools = r.readU16();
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
    }
    void operator()(const Welcome& m) {
        w.writeU8(static_cast<std::uint8_t>(MsgType::Welcome));
        w.writeU8(m.yourId);
        w.writeU32(m.yourAvatar);
        w.writeU32(m.hostTick);
        w.writeBits(m.difficulty, 3);
        w.writeU8(static_cast<std::uint8_t>(m.players.size()));
        for (const auto& p : m.players) put(w, p);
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
        default: return std::nullopt;
    }
    if (r.overflowed()) return std::nullopt;
    return out;
}

bool isReliable(const Message& msg) {
    return !std::holds_alternative<ActorSnapshot>(msg) && !std::holds_alternative<Heartbeat>(msg);
}

}  // namespace wp
