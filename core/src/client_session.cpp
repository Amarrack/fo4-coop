#include "wp/session.h"

namespace wp {

ClientSession::ClientSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb)
    : transport_(transport), cfg_(std::move(cfg)), cb_(std::move(cb)) {}

bool ClientSession::join(const std::string& address) {
    conn_ = transport_.connect(address);
    if (!conn_) return false;
    state_ = State::Connecting;
    return true;
}

void ClientSession::leave() {
    if (conn_) transport_.disconnect(conn_);
    state_ = State::Disconnected;
}

void ClientSession::update(Tick now) {
    now_ = now;
    TransportEvent ev;
    while (transport_.poll(ev)) {
        if (ev.conn != conn_) continue;
        switch (ev.type) {
            case TransportEvent::Type::Connected: {
                Hello h;
                h.gameVersion = cfg_.gameVersion;
                h.modVersion = cfg_.modVersion;
                h.loadOrderHash = cfg_.loadOrderHash;
                h.name = cfg_.playerName;
                send(h);
                break;
            }
            case TransportEvent::Type::Disconnected:
                if (state_ != State::Rejected) state_ = State::Disconnected;
                break;
            case TransportEvent::Type::Data: onData(ev.data); break;
        }
    }
    if (state_ == State::InSession && now_ - lastHeartbeat_ >= cfg_.heartbeatEvery) {
        lastHeartbeat_ = now_;
        send(Heartbeat{now_});
    }
}

void ClientSession::onData(const std::vector<std::uint8_t>& bytes) {
    auto msg = decode(bytes);
    if (!msg) return;

    if (auto* w = std::get_if<Welcome>(&*msg)) {
        state_ = State::InSession;
        id_ = w->yourId;
        avatar_ = w->yourAvatar;
        hostDifficulty_ = w->difficulty;
        registry_.insert({avatar_, EntityKind::PlayerAvatar, id_, 0});
        players_[id_] = cfg_.playerName;
        for (const auto& p : w->players) players_[p.id] = p.name;
    } else if (auto* r = std::get_if<Reject>(&*msg)) {
        state_ = State::Rejected;
        if (cb_.onRejected) cb_.onRejected(*r);
    } else if (auto* j = std::get_if<PlayerJoined>(&*msg)) {
        players_[j->player.id] = j->player.name;
        registry_.insert({j->avatar, EntityKind::PlayerAvatar, j->player.id, 0});
        if (cb_.onPlayerJoined) cb_.onPlayerJoined(j->player, j->avatar);
    } else if (auto* l = std::get_if<PlayerLeft>(&*msg)) {
        players_.erase(l->id);
        for (const auto& e : registry_.list(EntityKind::PlayerAvatar))
            if (e.owner == l->id) {
                remote_.erase(e.id);
                appearance_.erase(e.id);
                equipment_.erase(e.id);
            }
        registry_.releasePlayer(l->id);
        if (cb_.onPlayerLeft) cb_.onPlayerLeft(l->id);
    } else if (auto* s = std::get_if<ActorSnapshot>(&*msg)) {
        if (registry_.isOwner(s->state.id, id_)) return;  // we are the authority; ignore echoes
        if (!registry_.find(s->state.id)) registry_.insert({s->state.id, EntityKind::Npc, kHostPlayer, 0});
        remote_[s->state.id].push(s->state, now_);
        if (cb_.onActorState) cb_.onActorState(s->state);
    } else if (auto* o = std::get_if<OwnershipChange>(&*msg)) {
        if (!registry_.find(o->id)) registry_.insert({o->id, EntityKind::Npc, o->owner, 0});
        else registry_.setOwner(o->id, o->owner);
        if (o->owner == id_) remote_.erase(o->id);  // we simulate it now
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(o->id, o->owner);
    } else if (auto* res = std::get_if<InteractResult>(&*msg)) {
        if (cb_.onInteractResult) cb_.onInteractResult(*res);
    } else if (auto* hit = std::get_if<HitEvent>(&*msg)) {
        if (cb_.onHit) cb_.onHit(*hit);
    } else if (auto* c = std::get_if<Chat>(&*msg)) {
        if (cb_.onChat) cb_.onChat(*c);
    } else if (auto* look = std::get_if<Appearance>(&*msg)) {
        look->revision = ++lookRevision_;
        appearance_[look->avatar] = *look;
    } else if (auto* gear = std::get_if<Equipment>(&*msg)) {
        gear->revision = ++lookRevision_;
        equipment_[gear->avatar] = *gear;
    }
}

bool ClientSession::publish(const ActorState& s) {
    if (state_ != State::InSession || !registry_.isOwner(s.id, id_)) return false;
    send(ActorSnapshot{s});
    return true;
}

std::uint16_t ClientSession::requestInteract(InteractRequest req) {
    req.requestId = nextRequest_++;
    if (nextRequest_ == 0) nextRequest_ = 1;
    send(req);
    return req.requestId;
}

void ClientSession::sendHit(const HitEvent& hit) { send(hit); }
void ClientSession::sendChat(const std::string& text) { send(Chat{id_, text}); }

bool ClientSession::publishAppearance(Appearance a) {
    if (state_ != State::InSession) return false;
    a.avatar = avatar_;
    send(a);
    return true;
}

bool ClientSession::publishEquipment(Equipment e) {
    if (state_ != State::InSession) return false;
    e.avatar = avatar_;
    send(e);
    return true;
}

const Appearance* ClientSession::appearanceOf(NetId avatar) const {
    auto it = appearance_.find(avatar);
    return it == appearance_.end() ? nullptr : &it->second;
}

const Equipment* ClientSession::equipmentOf(NetId avatar) const {
    auto it = equipment_.find(avatar);
    return it == equipment_.end() ? nullptr : &it->second;
}

std::optional<ActorState> ClientSession::sampleRemote(NetId id, double renderTick) const {
    auto it = remote_.find(id);
    if (it == remote_.end()) return std::nullopt;
    return it->second.sample(renderTick);
}

std::optional<ActorState> ClientSession::sampleRemoteNow(NetId id, double nowTick) const {
    auto it = remote_.find(id);
    if (it == remote_.end()) return std::nullopt;
    return it->second.sampleNow(nowTick);
}

std::vector<NetId> ClientSession::remoteAvatars() const {
    std::vector<NetId> out;
    for (const auto& e : registry_.list(EntityKind::PlayerAvatar))
        if (e.owner != id_) out.push_back(e.id);
    return out;
}

void ClientSession::send(const Message& msg) {
    if (!conn_) return;
    transport_.send(conn_, encode(msg), isReliable(msg) ? Channel::Reliable : Channel::Unreliable);
}

}  // namespace wp
