#include <algorithm>

#include "wp/session.h"

namespace wp {

const char* toString(RejectReason r) {
    switch (r) {
        case RejectReason::ProtocolMismatch: return "protocol version differs";
        case RejectReason::GameVersionMismatch: return "Fallout 4 version differs";
        case RejectReason::ModVersionMismatch: return "mod version differs";
        case RejectReason::LoadOrderMismatch: return "load order differs";
        case RejectReason::SessionFull: return "session is full";
        case RejectReason::Banned: return "you were removed from this session";
        case RejectReason::Malformed: return "bad handshake";
    }
    return "unknown";
}

HostSession::HostSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb)
    : transport_(transport), cfg_(std::move(cfg)), cb_(std::move(cb)) {}

bool HostSession::start(std::uint16_t port) {
    if (!transport_.listen(port)) return false;
    avatar_ = registry_.create(EntityKind::PlayerAvatar, kHostPlayer);
    return true;
}

void HostSession::update(Tick now) {
    now_ = now;
    TransportEvent ev;
    while (transport_.poll(ev)) {
        switch (ev.type) {
            case TransportEvent::Type::Connected:
                peers_[ev.conn] = Peer{ev.conn, kNoPlayer, {}, kInvalidNetId, now_};
                break;
            case TransportEvent::Type::Disconnected: onLeave(ev.conn); break;
            case TransportEvent::Type::Data: {
                auto it = peers_.find(ev.conn);
                if (it != peers_.end()) onData(it->second, ev.data);
                break;
            }
        }
    }

    // Drop silent peers.
    std::vector<ConnId> stale;
    for (auto& [conn, p] : peers_)
        if (now_ - p.lastHeard > cfg_.timeoutAfter) stale.push_back(conn);
    for (ConnId c : stale) {
        transport_.disconnect(c);
        onLeave(c);
    }

    if (now_ - lastHeartbeat_ >= cfg_.heartbeatEvery) {
        lastHeartbeat_ = now_;
        broadcast(Heartbeat{now_});
    }
}

void HostSession::onData(Peer& peer, const std::vector<std::uint8_t>& bytes) {
    peer.lastHeard = now_;
    auto msg = decode(bytes);
    if (!msg) return;

    if (peer.id == kNoPlayer) {
        if (auto* hello = std::get_if<Hello>(&*msg)) onHello(peer, *hello);
        else reject(peer, RejectReason::Malformed, "expected Hello");
        return;
    }

    if (auto* snap = std::get_if<ActorSnapshot>(&*msg)) {
        // Only the owner may move an actor. Anything else is a bug or a cheat.
        if (!registry_.isOwner(snap->state.id, peer.id)) {
            ++droppedSnapshots_;
            return;
        }
        remote_[snap->state.id].push(snap->state, now_);
        if (cb_.onActorState) cb_.onActorState(snap->state);
        broadcast(*snap, peer.id);
    } else if (auto* req = std::get_if<InteractRequest>(&*msg)) {
        const InteractResult res = decide(*req, peer.id);
        broadcast(res);
        if (cb_.onInteractResult) cb_.onInteractResult(res);
    } else if (auto* hit = std::get_if<HitEvent>(&*msg)) {
        if (!registry_.isOwner(hit->attacker, peer.id)) return;  // can't attack as someone else
        const auto* target = registry_.find(hit->target);
        if (!target) return;
        if (target->owner == kHostPlayer) {
            if (cb_.onHit) cb_.onHit(*hit);
        } else if (Peer* owner = peerByPlayer(target->owner)) {
            sendTo(*owner, *hit);
        }
    } else if (auto* chat = std::get_if<Chat>(&*msg)) {
        Chat c{peer.id, chat->text};
        if (cb_.onChat) cb_.onChat(c);
        broadcast(c);
    } else if (auto* look = std::get_if<Appearance>(&*msg)) {
        if (look->avatar != peer.avatar) return;  // only your own character
        look->revision = ++lookRevision_;
        appearance_[look->avatar] = *look;
        broadcast(*look, peer.id);
    } else if (auto* gear = std::get_if<Equipment>(&*msg)) {
        if (gear->avatar != peer.avatar) return;
        gear->revision = ++lookRevision_;
        equipment_[gear->avatar] = *gear;
        broadcast(*gear, peer.id);
    }
    // Heartbeat: lastHeard already updated. Other types are host->guest only.
}

void HostSession::onHello(Peer& peer, const Hello& hello) {
    if (hello.protocol != kProtocolVersion)
        return reject(peer, RejectReason::ProtocolMismatch, "host protocol " + std::to_string(kProtocolVersion));
    if (hello.gameVersion != cfg_.gameVersion)
        return reject(peer, RejectReason::GameVersionMismatch, "host runs " + cfg_.gameVersion);
    if (hello.modVersion != cfg_.modVersion)
        return reject(peer, RejectReason::ModVersionMismatch, "host runs " + cfg_.modVersion);
    if (hello.loadOrderHash != cfg_.loadOrderHash)
        return reject(peer, RejectReason::LoadOrderMismatch, "plugin lists differ");

    PlayerId slot = kNoPlayer;
    for (PlayerId id = 1; id < kMaxPlayers; ++id)
        if (!peerByPlayer(id)) { slot = id; break; }
    if (slot == kNoPlayer) return reject(peer, RejectReason::SessionFull, "");

    peer.id = slot;
    peer.name = hello.name.substr(0, 32);
    peer.avatar = registry_.create(EntityKind::PlayerAvatar, slot);

    Welcome w;
    w.yourId = slot;
    w.yourAvatar = peer.avatar;
    w.hostTick = now_;
    w.difficulty = cfg_.difficulty;
    w.players.push_back({kHostPlayer, cfg_.playerName});
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != slot) w.players.push_back({p.id, p.name});
    sendTo(peer, w);

    // Tell the newcomer where everyone's avatar is, and about NPCs not owned by the host.
    sendTo(peer, PlayerJoined{{kHostPlayer, cfg_.playerName}, avatar_});
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != slot) sendTo(peer, PlayerJoined{{p.id, p.name}, p.avatar});

    broadcast(PlayerJoined{{slot, peer.name}, peer.avatar}, slot);
    if (cb_.onPlayerJoined) cb_.onPlayerJoined({slot, peer.name}, peer.avatar);

    // How everyone already here looks and what they carry.
    for (const auto& [id, a] : appearance_) sendTo(peer, a);
    for (const auto& [id, e] : equipment_) sendTo(peer, e);
}

void HostSession::onLeave(ConnId conn) {
    auto it = peers_.find(conn);
    if (it == peers_.end()) return;
    const PlayerId id = it->second.id;
    remote_.erase(it->second.avatar);
    appearance_.erase(it->second.avatar);
    equipment_.erase(it->second.avatar);
    peers_.erase(it);
    if (id == kNoPlayer) return;

    for (NetId moved : registry_.releasePlayer(id)) {
        broadcast(OwnershipChange{moved, kHostPlayer});
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(moved, kHostPlayer);
    }
    broadcast(PlayerLeft{id});
    if (cb_.onPlayerLeft) cb_.onPlayerLeft(id);
}

void HostSession::reject(Peer& peer, RejectReason reason, std::string detail) {
    sendTo(peer, Reject{reason, std::move(detail)});
    transport_.disconnect(peer.conn);
}

void HostSession::publish(const ActorState& s) {
    if (!registry_.isOwner(s.id, kHostPlayer)) return;
    broadcast(ActorSnapshot{s});
}

NetId HostSession::spawnNpc(std::uint32_t formId) {
    if (auto existing = registry_.findByForm(formId)) return *existing;
    return registry_.create(EntityKind::Npc, kHostPlayer, formId);
}

bool HostSession::transferOwnership(NetId id, PlayerId to) {
    if (to != kHostPlayer && !peerByPlayer(to)) return false;
    if (!registry_.setOwner(id, to)) return false;
    broadcast(OwnershipChange{id, to});
    if (cb_.onOwnershipChange) cb_.onOwnershipChange(id, to);
    return true;
}

InteractResult HostSession::interact(const InteractRequest& req) {
    InteractResult res = decide(req, kHostPlayer);
    broadcast(res);
    return res;
}

InteractResult HostSession::decide(const InteractRequest& req, PlayerId by) {
    InteractResult res{req.requestId, req.refForm, req.action, by, false};
    if (cb_.validateInteract) {
        res.accepted = cb_.validateInteract(req, by);
        return res;
    }
    switch (req.action) {
        case InteractAction::OpenDoor: res.accepted = openDoors_.insert(req.refForm).second; break;
        case InteractAction::CloseDoor: res.accepted = openDoors_.erase(req.refForm) > 0; break;
        case InteractAction::PickUp: res.accepted = takenItems_.insert(req.refForm).second; break;
        default: res.accepted = true; break;
    }
    return res;
}

void HostSession::sendHit(const HitEvent& hit) {
    if (!registry_.isOwner(hit.attacker, kHostPlayer)) return;
    const auto* target = registry_.find(hit.target);
    if (!target) return;
    if (target->owner == kHostPlayer) {
        if (cb_.onHit) cb_.onHit(hit);
    } else if (Peer* owner = peerByPlayer(target->owner)) {
        sendTo(*owner, hit);
    }
}

void HostSession::sendChat(const std::string& text) { broadcast(Chat{kHostPlayer, text}); }

void HostSession::publishAppearance(Appearance a) {
    a.avatar = avatar_;
    a.revision = ++lookRevision_;
    appearance_[a.avatar] = a;
    broadcast(a);
}

void HostSession::publishEquipment(Equipment e) {
    e.avatar = avatar_;
    e.revision = ++lookRevision_;
    equipment_[e.avatar] = e;
    broadcast(e);
}

const Appearance* HostSession::appearanceOf(NetId avatar) const {
    auto it = appearance_.find(avatar);
    return it == appearance_.end() ? nullptr : &it->second;
}

const Equipment* HostSession::equipmentOf(NetId avatar) const {
    auto it = equipment_.find(avatar);
    return it == equipment_.end() ? nullptr : &it->second;
}

void HostSession::kick(PlayerId id) {
    if (Peer* p = peerByPlayer(id)) {
        const ConnId c = p->conn;
        reject(*p, RejectReason::Banned, "kicked by host");
        onLeave(c);
    }
}

std::optional<ActorState> HostSession::sampleRemote(NetId id, double renderTick) const {
    auto it = remote_.find(id);
    if (it == remote_.end()) return std::nullopt;
    return it->second.sample(renderTick);
}

std::optional<ActorState> HostSession::sampleRemoteNow(NetId id, double nowTick) const {
    auto it = remote_.find(id);
    if (it == remote_.end()) return std::nullopt;
    return it->second.sampleNow(nowTick);
}

std::vector<NetId> HostSession::remoteAvatars() const {
    std::vector<NetId> out;
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer) out.push_back(p.avatar);
    return out;
}

std::vector<PlayerInfo> HostSession::players() const {
    std::vector<PlayerInfo> out{{kHostPlayer, cfg_.playerName}};
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer) out.push_back({p.id, p.name});
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.id < b.id; });
    return out;
}

void HostSession::sendTo(const Peer& peer, const Message& msg) {
    transport_.send(peer.conn, encode(msg), isReliable(msg) ? Channel::Reliable : Channel::Unreliable);
}

void HostSession::broadcast(const Message& msg, PlayerId except) {
    const auto bytes = encode(msg);
    const auto ch = isReliable(msg) ? Channel::Reliable : Channel::Unreliable;
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != except) transport_.send(c, bytes, ch);
}

HostSession::Peer* HostSession::peerByPlayer(PlayerId id) {
    for (auto& [c, p] : peers_)
        if (p.id == id) return &p;
    return nullptr;
}

}  // namespace wp
