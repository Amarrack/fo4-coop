#include <algorithm>
#include <format>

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
    if (!transport_.listen(port)) {
        log(LogLevel::Error, std::format("host: could not listen on port {}", port));
        return false;
    }
    avatar_ = registry_.create(EntityKind::PlayerAvatar, kHostPlayer);
    log(LogLevel::Info, std::format("host: listening on port {}, protocol {}, game {}, mod {}, load order {:016X}, "
                                    "difficulty {}, host avatar {}",
                                    port, kProtocolVersion, cfg_.gameVersion, cfg_.modVersion, cfg_.loadOrderHash,
                                    static_cast<int>(cfg_.difficulty), avatar_));
    return true;
}

void HostSession::update(Tick now) {
    now_ = now;
    TransportEvent ev;
    while (transport_.poll(ev)) {
        switch (ev.type) {
            case TransportEvent::Type::Connected:
                peers_[ev.conn] = Peer{ev.conn, kNoPlayer, {}, kInvalidNetId, now_, LinkMeter{}};
                log(LogLevel::Info, std::format("host: connection {} opened; waiting for its Hello", ev.conn));
                break;
            case TransportEvent::Type::Disconnected:
                log(LogLevel::Info, std::format("host: connection {} closed by the other side", ev.conn));
                onLeave(ev.conn);
                break;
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
        if (now_ - p.lastHeard > cfg_.timeoutAfter) {
            stale.push_back(conn);
            log(LogLevel::Warn, std::format("host: player {} ({}, connection {}) silent for {:.1f} s; dropping",
                                            static_cast<int>(p.id), p.name, conn,
                                            static_cast<double>(now_ - p.lastHeard) / kTickRate));
        }
    for (ConnId c : stale) {
        transport_.disconnect(c);
        onLeave(c);
    }

    if (now_ - lastHeartbeat_ >= cfg_.heartbeatEvery) {
        lastHeartbeat_ = now_;
        broadcast(Heartbeat{now_});
    }

    // Round trips and loss, per guest.
    const auto ms = nowMs();
    for (auto& [c, p] : peers_) {
        if (p.id == kNoPlayer) continue;
        p.meter.expire(ms);
        if (auto ping = p.meter.due(ms, cfg_.pingEveryMs)) sendTo(p, *ping);
    }
}

void HostSession::count(Peer& peer, const std::vector<std::uint8_t>& bytes, Channel ch, bool outgoing) {
    if (outgoing) peer.meter.countOut(bytes);
    else peer.meter.countIn(bytes);
    if (cb_.onPacket)
        cb_.onPacket(PacketTrace{outgoing, peer.id, bytes.empty() ? std::uint8_t{0} : bytes[0], bytes.size(), ch});
}

std::vector<LinkStats> HostSession::linkStats() const {
    std::vector<LinkStats> out;
    for (auto& [c, p] : peers_) {
        if (p.id == kNoPlayer) continue;
        out.push_back(p.meter.stats());
        out.back().player = p.id;
    }
    std::sort(out.begin(), out.end(), [](auto& a, auto& b) { return a.player < b.player; });
    return out;
}

void HostSession::onData(Peer& peer, const std::vector<std::uint8_t>& bytes) {
    peer.lastHeard = now_;
    count(peer, bytes, Channel::Reliable, false);
    auto msg = decode(bytes);
    if (!msg) {
        log(LogLevel::Warn, std::format("host: unreadable packet from connection {} (player {}): {} bytes, {}",
                                        peer.conn, static_cast<int>(peer.id), bytes.size(),
                                        bytes.empty() ? std::string("empty") : msgTypeName(bytes[0])));
        return;
    }

    if (peer.id == kNoPlayer) {
        if (auto* hello = std::get_if<Hello>(&*msg)) onHello(peer, *hello);
        else if (std::holds_alternative<Ping>(*msg) || std::holds_alternative<Pong>(*msg) ||
                 std::holds_alternative<Heartbeat>(*msg)) {
            // A ping that overtook the Hello: harmless.
        } else {
            log(LogLevel::Warn, std::format("host: connection {} sent {} before Hello", peer.conn,
                                            msgTypeName(bytes[0])));
            reject(peer, RejectReason::Malformed, "expected Hello");
        }
        return;
    }

    if (auto* ping = std::get_if<Ping>(&*msg)) {
        sendTo(peer, Pong{ping->seq, ping->sentMs});
        return;
    }
    if (auto* pong = std::get_if<Pong>(&*msg)) {
        peer.meter.onPong(*pong, nowMs());
        return;
    }

    if (auto* snap = std::get_if<ActorSnapshot>(&*msg)) {
        // Only the owner may move an actor. Anything else is a bug or a cheat.
        if (!registry_.isOwner(snap->state.id, peer.id)) {
            ++droppedSnapshots_;
            // The first few and then every 100th, so a flood can't fill the log.
            if (forgedLogged_++ < 5 || droppedSnapshots_ % 100 == 0)
                log(LogLevel::Debug, std::format("host: dropped a snapshot of {} from player {}: not its owner "
                                                 "({} dropped so far)",
                                                 snap->state.id, static_cast<int>(peer.id), droppedSnapshots_));
            return;
        }
        remote_[snap->state.id].push(snap->state, now_);
        if (cb_.onActorState) cb_.onActorState(snap->state);
        broadcast(*snap, peer.id);
    } else if (auto* req = std::get_if<InteractRequest>(&*msg)) {
        const InteractResult res = decide(*req, peer.id);
        log(LogLevel::Debug, std::format("host: player {} asks action {} on {:08X} (request {}): {}",
                                         static_cast<int>(peer.id), static_cast<int>(req->action), req->refForm,
                                         req->requestId, res.accepted ? "accepted" : "refused"));
        broadcast(res);
        if (cb_.onInteractResult) cb_.onInteractResult(res);
    } else if (auto* hit = std::get_if<HitEvent>(&*msg)) {
        if (!registry_.isOwner(hit->attacker, peer.id)) {  // can't attack as someone else
            log(LogLevel::Debug, std::format("host: player {} sent a hit as {}, which it doesn't own; ignored",
                                             static_cast<int>(peer.id), hit->attacker));
            return;
        }
        const auto* target = registry_.find(hit->target);
        if (!target) {
            log(LogLevel::Debug, std::format("host: hit on unknown target {} from player {}; ignored", hit->target,
                                             static_cast<int>(peer.id)));
            return;
        }
        log(LogLevel::Debug, std::format("host: hit {} -> {} ({:.1f} damage), target owned by player {}",
                                         hit->attacker, hit->target, hit->damage, static_cast<int>(target->owner)));
        if (target->owner == kHostPlayer) {
            if (cb_.onHit) cb_.onHit(*hit);
        } else if (Peer* owner = peerByPlayer(target->owner)) {
            sendTo(*owner, *hit);
        }
    } else if (auto* ev = std::get_if<AnimEvent>(&*msg)) {
        if (!registry_.isOwner(ev->actor, peer.id)) {  // only the owner animates an actor
            log(LogLevel::Debug, std::format("host: player {} sent animation event '{}' for {}, which it doesn't own; "
                                             "ignored", static_cast<int>(peer.id), ev->name, ev->actor));
            return;
        }
        if (cb_.onAnimEvent) cb_.onAnimEvent(*ev);
        broadcast(*ev, peer.id);
    } else if (auto* chat = std::get_if<Chat>(&*msg)) {
        Chat c{peer.id, chat->text};
        if (cb_.onChat) cb_.onChat(c);
        broadcast(c);
    } else if (auto* look = std::get_if<Appearance>(&*msg)) {
        if (look->avatar != peer.avatar) {  // only your own character
            log(LogLevel::Warn, std::format("host: player {} sent a look for avatar {}, not its own; ignored",
                                            static_cast<int>(peer.id), look->avatar));
            return;
        }
        look->revision = ++lookRevision_;
        log(LogLevel::Info, std::format("host: player {} look update, revision {}, {} head parts",
                                        static_cast<int>(peer.id), look->revision, look->headParts.size()));
        appearance_[look->avatar] = *look;
        broadcast(*look, peer.id);
    } else if (auto* gear = std::get_if<Equipment>(&*msg)) {
        if (gear->avatar != peer.avatar) {
            log(LogLevel::Warn, std::format("host: player {} sent gear for avatar {}, not its own; ignored",
                                            static_cast<int>(peer.id), gear->avatar));
            return;
        }
        gear->revision = ++lookRevision_;
        log(LogLevel::Info, std::format("host: player {} gear update, revision {}, {} items",
                                        static_cast<int>(peer.id), gear->revision, gear->items.size()));
        equipment_[gear->avatar] = *gear;
        broadcast(*gear, peer.id);
    }
    // Heartbeat: lastHeard already updated. Other types are host->guest only.
}

void HostSession::onHello(Peer& peer, const Hello& hello) {
    log(LogLevel::Info, std::format("host: Hello from connection {}: name '{}', protocol {}, game {}, mod {}, "
                                    "load order {:016X}",
                                    peer.conn, hello.name, hello.protocol, hello.gameVersion, hello.modVersion,
                                    hello.loadOrderHash));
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
    // Names only label players (ids tell them apart), but two players called the same
    // (two PCs on one Steam account, say) get a number, so everyone can tell who is who.
    std::string name = hello.name.substr(0, 32);
    if (name.empty()) name = "Player " + std::to_string(slot);
    auto taken = [&](const std::string& n) {
        if (n == cfg_.playerName) return true;
        for (auto& [c, p] : peers_)
            if (&p != &peer && p.id != kNoPlayer && p.name == n) return true;
        return false;
    };
    if (taken(name)) {
        const std::string base = name.substr(0, 28);
        for (int k = 2; taken(name); ++k) name = base + " (" + std::to_string(k) + ")";
        log(LogLevel::Info, std::format("host: '{}' is taken; calling this player '{}'", hello.name, name));
    }
    peer.name = name;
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
    log(LogLevel::Info, std::format("host: '{}' joined as player {}, avatar {}; {} players now", peer.name,
                                    static_cast<int>(slot), peer.avatar, players().size()));
    if (cb_.onPlayerJoined) cb_.onPlayerJoined({slot, peer.name}, peer.avatar);

    // The actors of the host's world that are being mirrored right now.
    for (const auto& e : registry_.list(EntityKind::Npc))
        if (e.owner == kHostPlayer && e.formId) sendTo(peer, NpcSpawn{e.id, e.formId, e.baseForm});

    // How everyone already here looks and what they carry.
    for (const auto& [id, a] : appearance_) sendTo(peer, a);
    for (const auto& [id, e] : equipment_) sendTo(peer, e);
}

void HostSession::onLeave(ConnId conn) {
    auto it = peers_.find(conn);
    if (it == peers_.end()) return;
    const PlayerId id = it->second.id;
    {
        const auto& st = it->second.meter.stats();
        log(LogLevel::Info, std::format("host: connection {} gone (player {}, '{}'); link was rtt avg {:.0f} ms, "
                                        "loss {:.0f}%, {} packets in / {} out",
                                        conn, static_cast<int>(id), it->second.name, st.rttAvgMs, st.lossPercent,
                                        st.packetsIn, st.packetsOut));
    }
    remote_.erase(it->second.avatar);
    appearance_.erase(it->second.avatar);
    equipment_.erase(it->second.avatar);
    peers_.erase(it);
    if (id == kNoPlayer) return;

    for (NetId moved : registry_.releasePlayer(id)) {
        log(LogLevel::Info, std::format("host: {} goes back to the host (its owner left)", moved));
        broadcast(OwnershipChange{moved, kHostPlayer});
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(moved, kHostPlayer);
    }
    broadcast(PlayerLeft{id});
    if (cb_.onPlayerLeft) cb_.onPlayerLeft(id);
}

void HostSession::reject(Peer& peer, RejectReason reason, std::string detail) {
    log(LogLevel::Warn, std::format("host: rejecting connection {} ('{}'): {}{}{}", peer.conn, peer.name,
                                    toString(reason), detail.empty() ? "" : ": ", detail));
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

NetId HostSession::trackNpc(std::uint32_t refForm, std::uint32_t baseForm) {
    if (auto existing = registry_.findByForm(refForm)) return *existing;
    const NetId id = registry_.create(EntityKind::Npc, kHostPlayer, refForm, baseForm);
    broadcast(NpcSpawn{id, refForm, baseForm});
    return id;
}

bool HostSession::untrackNpc(NetId id) {
    const auto* e = registry_.find(id);
    if (!e || e->kind != EntityKind::Npc || e->owner != kHostPlayer) return false;
    registry_.remove(id);
    broadcast(NpcGone{id});
    return true;
}

bool HostSession::transferOwnership(NetId id, PlayerId to) {
    if (to != kHostPlayer && !peerByPlayer(to)) return false;
    if (!registry_.setOwner(id, to)) return false;
    log(LogLevel::Info, std::format("host: {} now simulated by player {}", id, static_cast<int>(to)));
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

bool HostSession::sendAnimEvent(NetId actor, const std::string& name) {
    if (name.empty() || !registry_.isOwner(actor, kHostPlayer)) return false;
    broadcast(AnimEvent{actor, name});
    return true;
}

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

void HostSession::sendTo(Peer& peer, const Message& msg) {
    const auto bytes = encode(msg);
    const auto ch = isReliable(msg) ? Channel::Reliable : Channel::Unreliable;
    count(peer, bytes, ch, true);
    transport_.send(peer.conn, bytes, ch);
}

void HostSession::broadcast(const Message& msg, PlayerId except) {
    const auto bytes = encode(msg);
    const auto ch = isReliable(msg) ? Channel::Reliable : Channel::Unreliable;
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != except) {
            count(p, bytes, ch, true);
            transport_.send(c, bytes, ch);
        }
}

HostSession::Peer* HostSession::peerByPlayer(PlayerId id) {
    for (auto& [c, p] : peers_)
        if (p.id == id) return &p;
    return nullptr;
}

}  // namespace wp
