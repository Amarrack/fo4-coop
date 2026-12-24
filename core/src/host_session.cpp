#include <algorithm>
#include <cmath>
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
    for (const auto& copy : events_.due()) broadcast(copy);
    checkTimeSkip();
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
    if (now_ - stewardsAt_ >= static_cast<Tick>(kTickRate)) {
        stewardsAt_ = now_;
        electStewards();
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
        if (remote_[snap->state.id].push(snap->state, now_) && cb_.onActorState) cb_.onActorState(snap->state);
        broadcast(*snap, peer.id);
    } else if (auto* batch = std::get_if<SnapshotBatch>(&*msg)) {
        SnapshotBatch onward;
        for (const auto& s : batch->states) {
            if (!registry_.isOwner(s.id, peer.id)) {
                ++droppedSnapshots_;
                if (forgedLogged_++ < 5 || droppedSnapshots_ % 100 == 0)
                    log(LogLevel::Debug, std::format("host: dropped a snapshot of {} from player {}: not its owner "
                                                     "({} dropped so far)",
                                                     s.id, static_cast<int>(peer.id), droppedSnapshots_));
                continue;
            }
            onward.states.push_back(s);  // repeats included: the others drop what they have
            if (remote_[s.id].push(s, now_) && cb_.onActorState) cb_.onActorState(s);
        }
        if (!onward.states.empty()) broadcast(onward, peer.id);
    } else if (auto* moves = std::get_if<ObjectMoves>(&*msg)) {
        for (auto& o : moves->objects) o.owner = peer.id;  // whoever sent it owns it
        noteObjects(moves->objects);
        if (cb_.onObjects) cb_.onObjects(moves->objects, false);
        broadcast(*moves, peer.id);
    } else if (auto* rest = std::get_if<ObjectRest>(&*msg)) {
        for (auto& o : rest->objects) o.owner = peer.id;
        noteObjects(rest->objects);
        if (cb_.onObjects) cb_.onObjects(rest->objects, true);
        broadcast(*rest, peer.id);
    } else if (auto* gone = std::get_if<ObjectGone>(&*msg)) {
        // About its own object, or about a copy it has of someone else's (it picked it up).
        noteGone(*gone);
        if (cb_.onObjectGone) cb_.onObjectGone(*gone);
        broadcast(*gone, peer.id);
    } else if (auto* holds = std::get_if<ContainerContents>(&*msg)) {
        if (!holds->container) return;
        holds->from = peer.id;            // a player speaks for its own game only
        if (cb_.onContents) cb_.onContents(*holds);
        broadcast(*holds, peer.id);
    } else if (auto* got = std::get_if<Collected>(&*msg)) {
        if (!got->item) return;
        got->player = peer.id;            // a player speaks for itself only
        const bool newRecord = !collectedIds_.count(got->item);
        if (!noteCollected(*got)) {
            log(LogLevel::Debug, std::format("host: player {} collected {:08X}, which the party already has",
                                             static_cast<int>(peer.id), got->item));
            return;
        }
        log(LogLevel::Info,
            newRecord ? std::format("host: player {} collected {:08X}{}; everyone gets it ({} for the party so far)",
                                    static_cast<int>(peer.id), got->item,
                                    got->ref ? std::format(" (world copy {:08X})", got->ref) : std::string(),
                                    collectedIds_.size())
                      : std::format("host: player {} picked up world copy {:08X} of {:08X}, which the party already has; "
                                    "everyone switches that copy off",
                                    static_cast<int>(peer.id), got->ref, got->item));
        if (cb_.onCollected) cb_.onCollected(*got);
        broadcast(*got, peer.id);
    } else if (auto* kill = std::get_if<KillXp>(&*msg)) {
        if (!kill->actor || !kill->xp || kill->xp > kMaxKillXp) return;
        kill->player = peer.id;           // a player speaks for itself only
        log(LogLevel::Debug, std::format("host: player {} was paid {} kill XP for {:08X}; every player gets it",
                                         static_cast<int>(peer.id), kill->xp, kill->actor));
        if (cb_.onKillXp) cb_.onKillXp(*kill);
        broadcast(*kill, peer.id);
    } else if (auto* reward = std::get_if<QuestReward>(&*msg)) {
        if (!validQuestReward(*reward)) return;
        reward->player = peer.id;         // a player speaks for itself only
        log(LogLevel::Info, std::format("host: player {} was handed {} of {:08X} as a reward (quest {:08X}); every "
                                        "player gets it",
                                        static_cast<int>(peer.id), reward->count, reward->item, reward->quest));
        if (cb_.onQuestReward) cb_.onQuestReward(*reward);
        broadcast(*reward, peer.id);
    } else if (auto* quest = std::get_if<QuestProgress>(&*msg)) {
        if (!quest->quest || !validQuestChange(quest->what)) return;
        quest->player = peer.id;          // a player speaks for itself only
        quest->late = false;
        if (!noteQuest(*quest)) {
            log(LogLevel::Debug, std::format("host: player {} quest {:08X} change {} {}: passed on a moment ago",
                                             static_cast<int>(peer.id), quest->quest, static_cast<int>(quest->what),
                                             quest->value));
            return;
        }
        log(LogLevel::Info, std::format("host: player {} quest {:08X} change {} {}; every player's game does the same",
                                        static_cast<int>(peer.id), quest->quest, static_cast<int>(quest->what),
                                        quest->value));
        if (cb_.onQuest) cb_.onQuest(*quest);
        broadcast(*quest, peer.id);
    } else if (auto* door = std::get_if<OpenState>(&*msg)) {
        if (!door->ref) return;
        door->player = peer.id;           // a player speaks for itself only
        noteOpenState(*door);
        if (cb_.onOpenState) cb_.onOpenState(*door);
        broadcast(*door, peer.id);
    } else if (auto* lock = std::get_if<LockState>(&*msg)) {
        if (!lock->ref) return;
        lock->player = peer.id;           // a player speaks for itself only
        noteLockState(*lock);
        if (cb_.onLockState) cb_.onLockState(*lock);
        broadcast(*lock, peer.id);
    } else if (auto* fac = std::get_if<FactionState>(&*msg)) {
        if (!fac->faction || fac->reaction > 3) return;
        fac->player = peer.id;            // a player speaks for itself only
        noteFactionState(*fac);
        if (cb_.onFactionState) cb_.onFactionState(*fac);
        broadcast(*fac, peer.id);
    } else if (auto* story = std::get_if<StoryEvent>(&*msg)) {
        // Which scenes play is the host's word alone.
        if (!validStoryEvent(*story) || story->kind == StoryKind::Scene) return;
        story->player = peer.id;          // a player speaks for itself only
        if (!noteStory(*story)) return;
        if (cb_.onStory) cb_.onStory(*story);
        broadcast(*story, peer.id);
    } else if (auto* sw = std::get_if<WorldSwitch>(&*msg)) {
        if (!validWorldSwitch(*sw)) return;
        sw->player = peer.id;             // a player speaks for itself only
        noteWorldSwitch(*sw);
        if (cb_.onWorldSwitch) cb_.onWorldSwitch(*sw);
        broadcast(*sw, peer.id);
    } else if (auto* fact = std::get_if<SettlementFact>(&*msg)) {
        if (!fact->subject.ref) return;
        fact->player = peer.id;           // a player speaks for itself only
        switch (fact->kind) {
            case FactKind::Wire:
                // A guest names the wires of its own game only.
                if (fact->subject.maker != peer.id || !fact->x.ref || !fact->y.ref) return;
                [[fallthrough]];
            case FactKind::Open:
                noteFact(*fact);
                if (cb_.onFact) cb_.onFact(*fact);
                broadcast(*fact, peer.id);
                break;
            case FactKind::Assign:
                // A wish: our game gives the settler the job, and then says how it stands.
                if (cb_.onFact) cb_.onFact(*fact);
                break;
            default: return;  // ratings, ownership and links are the host's to say
        }
    } else if (auto* fx = std::get_if<PlayerFx>(&*msg)) {
        fx->player = peer.id;             // a player speaks for itself only
        fx->slow = std::isfinite(fx->slow) ? std::clamp(fx->slow, kMinSlow, 1.0f) : 1.0f;
        fx_[peer.id] = *fx;
        if (cb_.onPlayerFx) cb_.onPlayerFx(*fx);
        broadcast(*fx, peer.id);
    } else if (auto* limbs = std::get_if<LimbsOff>(&*msg)) {
        limbs->player = peer.id;          // a player speaks for itself only
        // Limbs another game already reported off are no news.
        limbs->limbs = noteLimbsOff(*limbs);
        if (!limbs->limbs) return;
        if (cb_.onLimbsOff) cb_.onLimbsOff(*limbs);
        broadcast(*limbs, peer.id);
    } else if (auto* skip = std::get_if<TimeSkip>(&*msg)) {
        // A guest only ever asks; what passes is the host's to say.
        if (skip->phase == TimeSkipPhase::Asked && skip->hours > 0.f) noteTimeSkip(peer.id, skip->hours);
    } else if (auto* places = std::get_if<MapMarkers>(&*msg)) {
        MapMarkers news{peer.id, noteMarkers(places->markers)};  // a player speaks for itself only
        if (news.markers.empty()) return;
        if (cb_.onMapMarkers) cb_.onMapMarkers(news);
        broadcast(news, peer.id);
    } else if (auto* broke = std::get_if<Destruction>(&*msg)) {
        if (!broke->ref || !broke->stage) return;
        broke->player = peer.id;          // a player speaks for itself only
        // A stage someone already reported (two games saw the same barrel burn) is no news.
        if (!noteDestruction(*broke)) return;
        if (cb_.onDestruction) cb_.onDestruction(*broke);
        broadcast(*broke, peer.id);
    } else if (auto* thrown = std::get_if<Thrown>(&*msg)) {
        if (!thrown->number) return;
        thrown->player = peer.id;         // a player speaks for itself only
        if (cb_.onThrown) cb_.onThrown(*thrown);
        broadcast(*thrown, peer.id);
    } else if (auto* built = std::get_if<WorkshopChange>(&*msg)) {
        built->player = peer.id;          // a player speaks for itself only
        // What a guest builds is its own game's; only our own game says what stood before.
        if (built->what == BuildChange::Placed) built->maker = peer.id;
        if (built->what == BuildChange::AllTold || !noteWorkshop(*built)) {
            log(LogLevel::Debug, std::format("host: player {} workshop change {} to {}:{:08X} is no news or names nothing we "
                                             "know; dropped",
                                             static_cast<int>(peer.id), static_cast<int>(built->what),
                                             static_cast<int>(built->maker), built->ref));
            return;
        }
        if (cb_.onWorkshop) cb_.onWorkshop(*built);
        broadcast(*built, peer.id);
    } else if (auto* box = std::get_if<ContainerChange>(&*msg)) {
        if (!box->container || !box->item || !box->count) return;
        box->player = peer.id;            // a player speaks for itself only
        noteContainer(*box);
        if (cb_.onContainer) cb_.onContainer(*box);
        broadcast(*box, peer.id);
    } else if (auto* trig = std::get_if<TriggerEnter>(&*msg)) {
        if (!trig->trigger || trig->slot > 1) return;
        trig->player = peer.id;           // a player speaks for itself only
        log(LogLevel::Debug, std::format("host: player {} walked into trigger {:08X}", static_cast<int>(peer.id),
                                         trig->trigger));
        if (cb_.onTrigger) cb_.onTrigger(*trig);
    } else if (auto* area = std::get_if<PlayerArea>(&*msg)) {
        setAreaOf(peer.id, area->area);   // a player speaks for itself only
    } else if (auto* fate = std::get_if<ActorFate>(&*msg)) {
        fate->player = peer.id;           // a player speaks for itself only
        if (!noteFate(*fate)) return;
        log(LogLevel::Info, std::format("host: player {} says actor {:08X} {} where our game was not looking", static_cast<int>(peer.id),
                                        fate->actor, fate->dead ? "died" : "lives again"));
        if (cb_.onFate) cb_.onFate(*fate);
        broadcast(*fate, peer.id);
    } else if (auto* claim = std::get_if<NpcClaim>(&*msg)) {
        // Only a steward (a guest whose group the host is not in, and the lowest number of
        // it) runs actors, and only ones nobody has announced.
        if (!stewardsOn_ || !claim->refForm || stewardOf(peer.id) != peer.id || registry_.findByForm(claim->refForm)) return;
        std::size_t held = 0;
        for (const auto& e : registry_.list(EntityKind::Npc)) held += e.owner == peer.id ? 1 : 0;
        if (held >= 160) return;
        const NetId id = registry_.create(EntityKind::Npc, peer.id, claim->refForm, claim->baseForm);
        claimed_.insert(id);
        log(LogLevel::Debug, std::format("host: player {} runs actor {:08X} as the steward of its area (net id {})",
                                         static_cast<int>(peer.id), claim->refForm, id));
        broadcast(NpcSpawn{id, claim->refForm, claim->baseForm});
        broadcast(OwnershipChange{id, peer.id});
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(id, peer.id);
    } else if (auto* npcGone = std::get_if<NpcGone>(&*msg)) {
        const auto* e = registry_.find(npcGone->id);
        if (!e || e->kind != EntityKind::Npc || e->owner != peer.id) return;  // only its steward gives an actor up
        registry_.remove(npcGone->id);
        remote_.erase(npcGone->id);
        claimed_.erase(npcGone->id);
        broadcast(*npcGone, peer.id);
    } else if (auto* npcGear = std::get_if<NpcGear>(&*msg)) {
        const auto* e = registry_.find(npcGear->npc);
        if (!e || e->kind != EntityKind::Npc || e->owner != peer.id) return;
        broadcast(*npcGear, peer.id);
    } else if (auto* loot = std::get_if<NpcLoot>(&*msg)) {
        const auto id = registry_.findByForm(loot->actor);
        if (!id || !registry_.isOwner(*id, peer.id)) return;
        broadcast(*loot, peer.id);
    } else if (auto* life = std::get_if<PlayerLife>(&*msg)) {
        setLifeOf(peer.id, life->down);   // a player speaks for itself only
    } else if (auto* stim = std::get_if<StimpakRequest>(&*msg)) {
        decideStimpak(peer.id, stim->target);
    } else if (std::holds_alternative<CatchUp>(*msg)) {
        log(LogLevel::Info, std::format("host: player {} is past a loading screen; how the world stands is told again",
                                        static_cast<int>(peer.id)));
        sendCatchUp(peer);
        if (cb_.onCatchUp) cb_.onCatchUp(peer.id);
    } else if (std::holds_alternative<RespawnRequest>(*msg)) {
        if (!down_.count(peer.id)) {
            log(LogLevel::Debug, std::format("host: player {} gives up, but isn't down; ignored", static_cast<int>(peer.id)));
        } else {
            log(LogLevel::Info, std::format("host: player {} is down and gives up waiting", static_cast<int>(peer.id)));
            if (cb_.onGiveUp) cb_.onGiveUp(peer.id);
        }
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
    } else if (auto* sh = std::get_if<Shots>(&*msg)) {
        // Only for actors the sender simulates, and each shot once (it comes twice).
        Shots fresh = shotLedger_.fresh(*sh, [&](NetId id) { return registry_.isOwner(id, peer.id); });
        if (fresh.shots.empty() && fresh.impacts.empty()) return;
        if (cb_.onShots) cb_.onShots(fresh.shots, fresh.impacts);
        broadcast(fresh, peer.id);
        if (cfg_.eventRepeat > 0) {
            fresh.fast = true;
            broadcast(fresh, peer.id);
        }
    } else if (auto* ev = std::get_if<AnimEvent>(&*msg)) {
        if (!registry_.isOwner(ev->actor, peer.id)) {  // only the owner animates an actor
            log(LogLevel::Debug, std::format("host: player {} sent animation event '{}' for {}, which it doesn't own; "
                                             "ignored", static_cast<int>(peer.id), ev->name, ev->actor));
            return;
        }
        if (!events_.firstTime(*ev)) return;  // one of the unreliable copies of an event we have
        if (cb_.onAnimEvent) cb_.onAnimEvent(*ev);
        // On to the others: reliably, and once more unreliably so the last hop has a spare too.
        ev->fast = false;
        broadcast(*ev, peer.id);
        if (cfg_.eventRepeat > 0) {
            ev->fast = true;
            broadcast(*ev, peer.id);
        }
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
    peer.name = hello.name;   // also for the ones turned away below
    if (hello.protocol != kProtocolVersion)
        return reject(peer, RejectReason::ProtocolMismatch,
                      std::format("host protocol {}, guest protocol {}", kProtocolVersion, hello.protocol));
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

    // The sky and the clock of the host's world.
    if (world_) sendTo(peer, *world_);

    // Which area of the world everyone is in.
    for (const auto& [id, area] : area_)
        if (id != slot) sendTo(peer, PlayerArea{id, area});

    // The level every area's enemies are rolled at and when it refills, which places are
    // cleared, who died where not everyone was looking, and whose game runs which group.
    sendZonesTo(peer);
    for (const auto& [actor, fate] : fates_) sendTo(peer, fate);
    if (!stewards_.empty()) sendTo(peer, Stewards{stewards_});

    // Who is down right now.
    for (PlayerId id : down_) sendTo(peer, PlayerLife{id, true});

    // What was taken out of and put into the world's containers before this player came.
    for (const auto& [key, count] : containers_)
        if (count != 0) sendTo(peer, ContainerChange{kNoPlayer, key.first, key.second, count});

    // Every magazine and bobblehead the party has: the newcomer gets what they give too.
    for (const auto& got : collected_) sendTo(peer, got);
    // How the party's quests moved on this session: the newcomer's game catches up.
    for (auto q : quests_) {
        q.late = true;
        sendTo(peer, q);
    }
    // Bounties and how the factions stand, as the host's game and the party left them.
    for (auto [key, f] : factionStates_) {
        f.player = kNoPlayer;
        sendTo(peer, f);
    }
    // Doors, fridges and lids players opened (or closed again) before this player came.
    // Who has a light on, which chems are at work in whom, whose time is slowed.
    for (const auto& [id, fx] : fx_)
        if (id != peer.id) sendTo(peer, fx);
    // Limbs that came off and legendary enemies that mutated before this player came.
    for (const auto& [actor, limbs] : limbsOff_) sendTo(peer, LimbsOff{kNoPlayer, actor, limbs});
    for (const auto& [actor, spell] : mutated_) sendTo(peer, Mutation{actor, spell});
    // Locks first: a gate is unlocked before it swings open.
    for (const auto& [form, value] : worldValues_) sendTo(peer, StoryEvent{kNoPlayer, StoryKind::WorldValue, form, 0, value});
    for (const auto& [ref, locked] : lockStates_) sendTo(peer, LockState{kNoPlayer, ref, locked});
    for (const auto& [ref, open] : openStates_) sendTo(peer, OpenState{kNoPlayer, ref, open});
    // Mines that are gone, fixtures switched on or off, turrets switched off or turned.
    for (const auto& [key, sw] : switches_) sendTo(peer, sw);
    // Barrels, cars... that burnt or blew up before this player came.
    for (const auto& [ref, stage] : destruction_) sendTo(peer, Destruction{kNoPlayer, ref, stage});
    // Items of the world players took before this player came.
    for (const auto& [ref, owner] : worldGone_) sendTo(peer, ObjectGone{owner, ref});
    // What was built, moved and scrapped in the settlements.
    sendWorkshops(peer);
    // ... and how they stand: ratings, wires, switches, who works where.
    for (auto [key, f] : facts_) {
        f.player = kNoPlayer;
        sendTo(peer, f);
    }
    // The places the party has on its map.
    sendMarkersTo(peer);
}

void HostSession::sendCatchUp(Peer& peer) {
    // Where everyone is and who is down.
    for (const auto& [id, area] : area_)
        if (id != peer.id) sendTo(peer, PlayerArea{id, area});
    for (PlayerId id : down_) sendTo(peer, PlayerLife{id, true});
    if (world_) sendTo(peer, *world_);
    // Who died where this player's game was not looking.
    for (const auto& [actor, fate] : fates_) sendTo(peer, fate);
    // Doors and lids as they were left, broken things as far as they are broken, items
    // taken from the world. Each is how it stands now: hearing it twice does no harm.
    // Limbs that came off and legendary enemies that mutated while it was loading.
    for (const auto& [actor, limbs] : limbsOff_) sendTo(peer, LimbsOff{kNoPlayer, actor, limbs});
    for (const auto& [actor, spell] : mutated_) sendTo(peer, Mutation{actor, spell});
    // Locks first: a gate is unlocked before it swings open.
    for (const auto& [form, value] : worldValues_) sendTo(peer, StoryEvent{kNoPlayer, StoryKind::WorldValue, form, 0, value});
    for (const auto& [ref, locked] : lockStates_) sendTo(peer, LockState{kNoPlayer, ref, locked});
    for (const auto& [ref, open] : openStates_) sendTo(peer, OpenState{kNoPlayer, ref, open});
    // Mines that are gone, fixtures switched on or off, turrets switched off or turned.
    for (const auto& [key, sw] : switches_) sendTo(peer, sw);
    for (const auto& [ref, stage] : destruction_) sendTo(peer, Destruction{kNoPlayer, ref, stage});
    std::size_t gone = 0;
    for (const auto& [ref, owner] : worldGone_)
        if (owner != peer.id) {  // what it took itself its own game knows
            sendTo(peer, ObjectGone{owner, ref});
            ++gone;
        }
    sendWorkshops(peer);
    for (auto [key, f] : facts_) {
        f.player = kNoPlayer;
        sendTo(peer, f);
    }
    // The map: a save loaded behind that loading screen may know fewer places.
    sendMarkersTo(peer);
    log(LogLevel::Debug, std::format("host: told player {} again: {} locks, {} doors/lids, {} broken things, {} items taken from the world, "
                                     "{} built or moved and {} scrapped settlement objects",
                                     static_cast<int>(peer.id), lockStates_.size(), openStates_.size(), destruction_.size(), gone,
                                     built_.size(),
                                     scrapped_.size()));
}

namespace {
std::uint64_t builtKey(PlayerId maker, std::uint32_t ref) { return (static_cast<std::uint64_t>(maker) << 32) | ref; }
}  // namespace

void HostSession::sendWorkshops(Peer& peer) {
    // Each is how it stands now: hearing it twice does no harm.
    for (auto [key, c] : built_) {
        c.player = kNoPlayer;
        sendTo(peer, c);
    }
    for (const auto ref : scrapped_) {
        WorkshopChange c;
        c.what = BuildChange::Removed;
        c.ref = ref;
        sendTo(peer, c);
    }
    for (const auto workshop : workshopsTold_) {
        WorkshopChange c;
        c.what = BuildChange::AllTold;
        c.workshop = workshop;
        sendTo(peer, c);
    }
}

bool HostSession::noteWorkshop(const WorkshopChange& c) {
    if (!validBuildChange(c.what)) return false;
    if (c.what == BuildChange::AllTold) return c.workshop != 0 && workshopsTold_.insert(c.workshop).second;
    if (!c.ref) return false;
    const bool world = c.maker == kNoPlayer;
    // An id of the world is one from the game's files; one built while playing is not.
    if (world != (c.ref < 0xFF000000u)) return false;
    const auto key = builtKey(c.maker, c.ref);
    switch (c.what) {
        case BuildChange::Placed:
            if (world || !c.base) return false;
            if (built_.size() >= 20000 && !built_.count(key)) return true;  // still passed on, just not kept
            built_[key] = c;
            return true;
        case BuildChange::Moved: {
            if (world) {
                if (scrapped_.count(c.ref)) return false;  // gone: nothing to move
                if (built_.size() < 20000 || built_.count(key)) built_[key] = c;
                return true;
            }
            auto it = built_.find(key);
            if (it == built_.end()) return false;
            const auto base = it->second.base;
            it->second = c;
            it->second.what = BuildChange::Placed;  // for whoever joins later it simply stands there
            if (!it->second.base) it->second.base = base;
            return true;
        }
        case BuildChange::Removed:
            if (world) {
                built_.erase(key);
                if (scrapped_.size() >= 20000) return true;
                return scrapped_.insert(c.ref).second;  // scrapped twice is scrapped once
            }
            if (built_.erase(key) == 0) return false;
            dropFactsOf(c.maker, c.ref);
            return true;
        default: return false;
    }
}

void HostSession::sendThrown(Thrown thrown) {
    if (!thrown.number || !validThrowPhase(thrown.phase)) return;
    thrown.player = kHostPlayer;
    broadcast(thrown);
}

bool HostSession::sendWorkshop(WorkshopChange change) {
    change.player = kHostPlayer;
    if (!noteWorkshop(change)) return false;
    broadcast(change);
    return true;
}

void HostSession::noteObjects(const std::vector<ObjectState>& objects) {
    // An item of the world lying somewhere again (dropped back by whoever took it).
    for (const auto& o : objects)
        if (o.ref && o.ref < 0xFF000000u && o.itemOf == kNoPlayer) worldGone_.erase(o.ref);
}

void HostSession::noteGone(const ObjectGone& g) {
    // Only items of the world itself: an id the game made while playing means another
    // object in every game, and a copy's owner removes it at once.
    if (!g.ref || g.ref >= 0xFF000000u) return;
    if (worldGone_.size() < 20000 || worldGone_.count(g.ref)) worldGone_[g.ref] = g.owner;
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

    // What the one who left ran as a steward is nobody's now: the next steward of that
    // area (or the host, when it gets there) announces its own.
    dropNpcsOf(id);
    for (NetId moved : registry_.releasePlayer(id)) {
        log(LogLevel::Info, std::format("host: {} goes back to the host (its owner left)", moved));
        broadcast(OwnershipChange{moved, kHostPlayer});
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(moved, kHostPlayer);
    }
    broadcast(PlayerLeft{id});
    if (cb_.onPlayerLeft) cb_.onPlayerLeft(id);
    area_.erase(id);
    fx_.erase(id);
    // The one who left may have been the last one standing.
    down_.erase(id);
    checkWipe();
}

void HostSession::reject(Peer& peer, RejectReason reason, std::string detail) {
    log(LogLevel::Warn, std::format("host: rejecting connection {} ('{}'): {}{}{}", peer.conn, peer.name,
                                    toString(reason), detail.empty() ? "" : ": ", detail));
    const Reject r{reason, std::move(detail)};
    sendTo(peer, r);
    if (cb_.onRefused) cb_.onRefused(peer.name, r);
    transport_.disconnect(peer.conn);
}

void HostSession::publish(const ActorState& s) {
    if (!registry_.isOwner(s.id, kHostPlayer)) return;
    if (s.id == avatar_) ownPos_ = s.pos, haveOwnPos_ = true;
    broadcast(ActorSnapshot{s});
}

NetId HostSession::spawnNpc(std::uint32_t formId) {
    if (auto existing = registry_.findByForm(formId)) return *existing;
    return registry_.create(EntityKind::Npc, kHostPlayer, formId);
}

NetId HostSession::trackNpc(std::uint32_t refForm, std::uint32_t baseForm) {
    if (auto existing = registry_.findByForm(refForm)) {
        // A guest ran it as the steward of its area, and now our own game has it: ours counts.
        if (const auto* e = registry_.find(*existing); e && e->kind == EntityKind::Npc && e->owner != kHostPlayer) {
            log(LogLevel::Info, std::format("host: actor {:08X} (net id {}) was run by player {}; our own game has it now and takes over",
                                            refForm, *existing, static_cast<int>(e->owner)));
            remote_.erase(*existing);
            claimed_.erase(*existing);
            transferOwnership(*existing, kHostPlayer);
        }
        return *existing;
    }
    const NetId id = registry_.create(EntityKind::Npc, kHostPlayer, refForm, baseForm);
    broadcast(NpcSpawn{id, refForm, baseForm});
    return id;
}

bool HostSession::untrackNpc(NetId id) {
    const auto* e = registry_.find(id);
    if (!e || e->kind != EntityKind::Npc || e->owner != kHostPlayer) return false;
    registry_.remove(id);
    sentPast_.erase(id);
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

bool HostSession::sendAnimEvent(NetId actor, const std::string& name, Tick tick) {
    if (name.empty() || !registry_.isOwner(actor, kHostPlayer)) return false;
    const int copies = std::clamp(cfg_.eventRepeat, 0, 3);
    AnimEvent ev = events_.stamp(AnimEvent{actor, name, tick ? tick : now_}, now_, copies - 1);
    broadcast(ev);
    if (copies > 0) {
        ev.fast = true;
        broadcast(ev);
    }
    return true;
}

std::size_t HostSession::publishMany(const std::vector<ActorState>& states) {
    std::vector<ActorState> own;
    for (const auto& s : states) {
        if (s.id == avatar_) ownPos_ = s.pos, haveOwnPos_ = true;
        if (registry_.isOwner(s.id, kHostPlayer)) own.push_back(s);
    }
    const auto batches = batchWithRepeats(own, sentPast_, cfg_.snapshotRepeat);
    for (const auto& b : batches) broadcast(b);
    return batches.size();
}

void HostSession::sendObjects(std::vector<ObjectState> objects, bool rest) {
    for (auto& o : objects) o.owner = kHostPlayer;
    noteObjects(objects);
    for (std::size_t i = 0; i < objects.size(); i += kMaxBatchObjects) {
        std::vector<ObjectState> part(objects.begin() + static_cast<std::ptrdiff_t>(i),
                                      objects.begin() + static_cast<std::ptrdiff_t>(std::min(objects.size(), i + kMaxBatchObjects)));
        if (rest) broadcast(ObjectRest{std::move(part)});
        else broadcast(ObjectMoves{std::move(part)});
    }
}

void HostSession::setArea(std::uint32_t area) { setAreaOf(kHostPlayer, area); }

void HostSession::setAreaOf(PlayerId id, std::uint32_t area) {
    if (const auto it = area_.find(id); it != area_.end() && it->second == area) return;
    area_[id] = area;
    log(LogLevel::Info, std::format("host: player {} is in area {:08X} now", static_cast<int>(id), area));
    broadcast(PlayerArea{id, area}, id);
    if (id != kHostPlayer && cb_.onArea) cb_.onArea(PlayerArea{id, area});
}

void HostSession::setLife(bool down) { setLifeOf(kHostPlayer, down); }

void HostSession::setLifeOf(PlayerId id, bool down) {
    if ((down_.count(id) != 0) == down) return;
    if (down) down_.insert(id);
    else down_.erase(id);
    if (!down) wipeAsked_ = false;
    log(LogLevel::Info, std::format("host: player {} is {}; {} of {} players down", static_cast<int>(id),
                                    down ? "DOWN" : "up again", down_.size(), players().size()));
    broadcast(PlayerLife{id, down}, id);
    if (id != kHostPlayer && cb_.onLife) cb_.onLife(PlayerLife{id, down});
    checkWipe();
}

void HostSession::checkWipe() {
    if (wipeAsked_ || !down_.count(kHostPlayer)) return;
    for (const auto& [c, p] : peers_)
        if (p.id != kNoPlayer && !down_.count(p.id)) return;
    wipeAsked_ = true;
    log(LogLevel::Info, std::format("host: all {} players are down: the party respawns", players().size()));
    if (cb_.onWipe) cb_.onWipe();
}

bool HostSession::useStimpak(PlayerId target) { return decideStimpak(kHostPlayer, target); }

bool HostSession::decideStimpak(PlayerId by, PlayerId target) {
    const bool known = target == kHostPlayer || peerByPlayer(target) != nullptr;
    if (by == target || !known || down_.count(by)) {
        log(LogLevel::Debug, std::format("host: player {} can't use a stimpak on player {} ({})", static_cast<int>(by),
                                         static_cast<int>(target),
                                         by == target ? "that is the same player" : !known ? "no such player" : "the giver is down"));
        return false;
    }
    const bool revived = down_.erase(target) != 0;
    if (revived) wipeAsked_ = false;
    const StimpakUsed used{target, by, revived};
    log(LogLevel::Info, std::format("host: player {} used a stimpak on player {}: {}", static_cast<int>(by),
                                    static_cast<int>(target), revived ? "revived" : "healed"));
    broadcast(used);
    if (cb_.onStimpak) cb_.onStimpak(used);
    return true;
}

PartyRespawn HostSession::respawn(PlayerId player, std::uint32_t place) {
    const PartyRespawn m{player, place, ++respawns_};
    if (player == kNoPlayer) down_.clear();
    else down_.erase(player);
    wipeAsked_ = false;
    log(LogLevel::Info, std::format("host: respawn {}: {} to place {:08X}", m.number,
                                    player == kNoPlayer ? std::string("the whole party goes")
                                                        : std::format("player {} goes", static_cast<int>(player)),
                                    place));
    broadcast(m);
    return m;
}

void HostSession::sendWorld(const WorldState& world) {
    world_ = world;
    broadcast(world);
}

std::vector<MarkerState> HostSession::noteMarkers(const std::vector<MarkerState>& markers) {
    std::vector<MarkerState> news;
    for (const auto& m : markers) {
        const std::uint8_t flags = m.flags & (kMarkerVisible | kMarkerCanTravel);
        if (!m.ref || !flags) continue;
        if (markers_.size() >= 5000 && !markers_.count(m.ref)) continue;
        auto& known = markers_[m.ref];
        if ((known | flags) == known) continue;  // the party has it already
        known |= flags;
        news.push_back({m.ref, known});
        if (news.size() >= kMaxMarkersPerMessage) break;
    }
    return news;
}

void HostSession::sendMapMarkers(const std::vector<MarkerState>& markers) {
    for (std::size_t at = 0; at < markers.size(); at += kMaxMarkersPerMessage) {
        const auto end = std::min(markers.size(), at + kMaxMarkersPerMessage);
        MapMarkers news{kHostPlayer, noteMarkers({markers.begin() + at, markers.begin() + end})};
        if (!news.markers.empty()) broadcast(news);
    }
}

void HostSession::sendMarkersTo(Peer& peer) {
    MapMarkers all{kNoPlayer, {}};
    for (const auto& [ref, flags] : markers_) {
        all.markers.push_back({ref, flags});
        if (all.markers.size() == kMaxMarkersPerMessage) {
            sendTo(peer, all);
            all.markers.clear();
        }
    }
    if (!all.markers.empty()) sendTo(peer, all);
}

void HostSession::askTimeSkip(float hours) {
    if (hours > 0.f && validTimeSkip(TimeSkip{kHostPlayer, TimeSkipPhase::Asked, hours, 0, 0})) noteTimeSkip(kHostPlayer, hours);
}

void HostSession::tellTimeSkip(const TimeSkip& t) {
    broadcast(t);
    if (cb_.onTimeSkip) cb_.onTimeSkip(t);
}

void HostSession::noteTimeSkip(PlayerId by, float hours) {
    if (!cfg_.timeSkipNeedsAll) {
        log(LogLevel::Info, std::format("host: player {} slept or waited {:.1f} hours; the time passes for everyone", static_cast<int>(by), hours));
        skipAsk_.reset();
        tellTimeSkip(TimeSkip{by, TimeSkipPhase::Passed, hours, 0, 0});
        return;
    }
    if (!skipAsk_) {
        skipAsk_ = SkipAsk{by, hours, {}, nowMs()};
        log(LogLevel::Info, std::format("host: player {} slept or waited {:.1f} hours; the time passes once everyone has", static_cast<int>(by), hours));
    }
    const bool added = skipAsk_->yes.insert(by).second;
    checkTimeSkip();
    // Still open: everyone hears how far it is (the first ask, and each new yes).
    if (skipAsk_ && added) {
        std::size_t players = 1;
        for (const auto& [conn, peer] : peers_)
            if (peer.id != kNoPlayer) ++players;
        tellTimeSkip(TimeSkip{skipAsk_->first, TimeSkipPhase::Asked, skipAsk_->hours, static_cast<std::uint8_t>(skipAsk_->yes.size()),
                              static_cast<std::uint8_t>(players)});
    }
}

// Passes the time once every player now in the session has said yes (someone who had not
// may have left), drops the ask when its time limit is over.
void HostSession::checkTimeSkip() {
    if (!skipAsk_) return;
    bool all = skipAsk_->yes.count(kHostPlayer) != 0;
    for (const auto& [conn, peer] : peers_)
        if (peer.id != kNoPlayer && !skipAsk_->yes.count(peer.id)) all = false;
    if (all) {
        const TimeSkip passed{skipAsk_->first, TimeSkipPhase::Passed, skipAsk_->hours, 0, 0};
        log(LogLevel::Info, std::format("host: every player has slept or waited; {:.1f} hours pass (player {} asked first)",
                                        passed.hours, static_cast<int>(passed.player)));
        skipAsk_.reset();
        tellTimeSkip(passed);
    } else if (nowMs() - skipAsk_->atMs > cfg_.timeSkipWindowMs) {
        const TimeSkip lapsed{skipAsk_->first, TimeSkipPhase::Lapsed, skipAsk_->hours, 0, 0};
        log(LogLevel::Info, std::format("host: not every player slept or waited in time; no time passes (player {} had asked)",
                                        static_cast<int>(lapsed.player)));
        skipAsk_.reset();
        tellTimeSkip(lapsed);
    }
}

void HostSession::sendObjectGone(std::uint32_t ref, PlayerId owner) {
    const ObjectGone g{owner == kNoPlayer ? kHostPlayer : owner, ref};
    if (owner == kNoPlayer) noteGone(g);  // the host's own: of the world, or its own drop
    broadcast(g);
}

void HostSession::sendContents(ContainerContents contents) {
    if (!contents.container) return;
    if (contents.from == kNoPlayer) contents.from = kHostPlayer;
    broadcast(contents);
}

bool HostSession::noteCollected(const Collected& got) {
    const bool newRecord = collectedIds_.insert(got.item).second;
    const bool newRef = got.ref && collectedRefs_.insert(got.ref).second;
    if (!newRecord && !newRef) return false;
    // Kept for whoever joins later: the record once, and every world copy picked up, so
    // their game switches those copies off too.
    if (collected_.size() < 4096) collected_.push_back(got);
    return true;
}

bool HostSession::sendCollected(std::uint32_t item, bool before, std::uint32_t ref) {
    if (!item) return false;
    const Collected got{before ? kNoPlayer : kHostPlayer, item, ref};
    if (!noteCollected(got)) return false;
    broadcast(got);
    return true;
}

void HostSession::sendRadio(const RadioLine& line) {
    if (line.scene && line.topic) broadcast(line);
}

void HostSession::sendKillXp(std::uint32_t actor, std::uint16_t xp) {
    if (actor && xp && xp <= kMaxKillXp) broadcast(KillXp{kHostPlayer, actor, xp});
}

void HostSession::sendEncounter(const Encounter& encounter) {
    if (encounter.quest) broadcast(encounter);
}

void HostSession::sendQuestReward(std::uint32_t item, std::uint32_t count, std::uint32_t quest) {
    const QuestReward r{kHostPlayer, item, count, quest};
    if (validQuestReward(r)) broadcast(r);
}

void HostSession::sendNpcGear(const NpcGear& gear) {
    if (gear.npc != kInvalidNetId) broadcast(gear);
}

bool HostSession::noteQuest(const QuestProgress& q) {
    const auto key = std::make_tuple(q.quest, static_cast<std::uint8_t>(q.what), q.value);
    auto it = questHeard_.find(key);
    if (it != questHeard_.end() && now_ - it->second < kQuestRepeatTicks) return false;
    questHeard_[key] = now_;
    if (quests_.size() < kMaxQuestRecord) quests_.push_back(q);
    return true;
}

bool HostSession::sendQuest(std::uint32_t quest, QuestChange what, std::uint16_t value) {
    if (!quest || !validQuestChange(what)) return false;
    const QuestProgress q{kHostPlayer, quest, what, value, false};
    if (!noteQuest(q)) return false;
    broadcast(q);
    return true;
}

bool HostSession::noteDestruction(const Destruction& d) {
    auto it = destruction_.find(d.ref);
    if (it == destruction_.end()) {
        if (destruction_.size() >= 20000) return true;  // still passed on, just not kept
        destruction_.emplace(d.ref, d.stage);
        return true;
    }
    if (d.stage <= it->second) return false;
    it->second = d.stage;
    return true;
}

void HostSession::sendDestruction(std::uint32_t ref, std::uint8_t stage) {
    if (!ref || !stage) return;
    const Destruction d{kHostPlayer, ref, stage};
    if (noteDestruction(d)) broadcast(d);
}

void HostSession::noteContainer(const ContainerChange& c) {
    if (containers_.size() < 20000 || containers_.count({c.container, c.item})) containers_[{c.container, c.item}] += c.count;
}

void HostSession::noteOpenState(const OpenState& o) {
    if (openStates_.size() < 20000 || openStates_.count(o.ref)) openStates_[o.ref] = o.open;
}

void HostSession::noteLockState(const LockState& l) {
    if (lockStates_.size() < 20000 || lockStates_.count(l.ref)) lockStates_[l.ref] = l.locked;
}

void HostSession::noteFactionState(const FactionState& f) {
    const auto key = std::make_pair(f.faction, f.other);
    if (factionStates_.size() < 20000 || factionStates_.count(key)) factionStates_[key] = f;
}

void HostSession::sendFactionState(FactionState f) {
    if (!f.faction || f.reaction > 3) return;
    f.player = kHostPlayer;
    noteFactionState(f);
    broadcast(f);
}
bool HostSession::noteStory(const StoryEvent& e) {
    if (e.kind != StoryKind::WorldValue) return true;
    const auto it = worldValues_.find(e.a);
    if (it != worldValues_.end()) {
        if (it->second == e.value) return false;  // two games saw the same talk set it: no news
        it->second = e.value;
        return true;
    }
    if (worldValues_.size() >= 4000) return false;
    worldValues_.emplace(e.a, e.value);
    return true;
}

void HostSession::sendStory(StoryKind kind, std::uint32_t a, std::uint32_t b, float value) {
    const StoryEvent e{kHostPlayer, kind, a, b, value};
    if (!validStoryEvent(e) || !noteStory(e)) return;
    broadcast(e);
}
void HostSession::noteWorldSwitch(const WorldSwitch& s) {
    const auto slot = switchSlot(s.kind);
    if (!slot) return;  // a use is an event, not how something stands
    const auto key = std::make_pair(s.ref, slot);
    if (switches_.size() >= 40000 && !switches_.count(key)) return;
    auto kept = s;
    kept.player = kNoPlayer;
    switches_[key] = kept;
}

void HostSession::sendWorldSwitch(WorldSwitch change) {
    if (!validWorldSwitch(change)) return;
    change.player = kHostPlayer;
    noteWorldSwitch(change);
    broadcast(change);
}
void HostSession::noteFact(const SettlementFact& f) {
    const std::tuple<std::uint8_t, PlayerId, std::uint32_t, std::uint32_t> key{
        static_cast<std::uint8_t>(f.kind), f.subject.maker, f.subject.ref, f.kind == FactKind::Value ? f.a : 0u};
    // Nobody's bed needs no telling to whoever joins later.
    if (f.kind == FactKind::Assign && !f.x.ref) {
        facts_.erase(key);
        return;
    }
    if (facts_.size() < 40000 || facts_.count(key)) facts_[key] = f;
}

// Something built is gone: so is its wire, its switch state, its owner; and a wire that hung on it.
void HostSession::dropFactsOf(PlayerId maker, std::uint32_t ref) {
    const FactRef gone{maker, ref};
    for (auto it = facts_.begin(); it != facts_.end();) {
        const auto& f = it->second;
        if (f.subject == gone || (f.kind == FactKind::Wire && (f.x == gone || f.y == gone))) it = facts_.erase(it);
        else ++it;
    }
}

void HostSession::sendFact(SettlementFact fact) {
    if (!fact.subject.ref) return;
    fact.player = kHostPlayer;
    noteFact(fact);
    broadcast(fact);
}
std::uint32_t HostSession::noteLimbsOff(const LimbsOff& l) {
    const std::uint32_t limbs = l.limbs & kLimbBits;
    if (!l.actor || !limbs) return 0;
    const auto it = limbsOff_.find(l.actor);
    if (it == limbsOff_.end()) {
        if (limbsOff_.size() >= 20000) limbsOff_.clear();  // a very long session: start the list over
        limbsOff_[l.actor] = limbs;
        return limbs;
    }
    const std::uint32_t news = limbs & ~it->second;
    it->second |= limbs;
    return news;
}

void HostSession::sendPlayerFx(bool light, float slow, std::vector<std::uint32_t> chems) {
    if (chems.size() > kMaxFxChems) chems.resize(kMaxFxChems);
    PlayerFx fx{kHostPlayer, light, std::isfinite(slow) ? std::clamp(slow, kMinSlow, 1.0f) : 1.0f, std::move(chems)};
    fx_[kHostPlayer] = fx;
    broadcast(fx);
}

void HostSession::sendLimbsOff(std::uint32_t actor, std::uint32_t limbs) {
    LimbsOff l{kHostPlayer, actor, limbs & kLimbBits};
    l.limbs = noteLimbsOff(l);
    if (l.limbs) broadcast(l);
}

std::size_t HostSession::sendZones(std::uint16_t hostLevel, std::uint32_t hours, const std::vector<ZoneInfo>& zones) {
    const bool levelNews = hostLevel != zoneHostLevel_;
    zoneHostLevel_ = hostLevel;
    zoneHours_ = hours;
    std::vector<ZoneInfo> news;
    for (const auto& z : zones) {
        if (!z.zone) continue;
        const auto it = zones_.find(z.zone);
        if (it != zones_.end() && it->second == z) continue;
        if (it == zones_.end() && zones_.size() >= 4000) continue;
        zones_[z.zone] = z;
        news.push_back(z);
    }
    // A zone the host has not been in locks at the host's level: when that changes, every
    // guest hears it, with a zone or without.
    if (news.empty() && levelNews) broadcast(ZoneStates{hostLevel, hours, {}});
    for (std::size_t at = 0; at < news.size(); at += kMaxZonesPerMessage) {
        const auto end = (std::min)(news.size(), at + kMaxZonesPerMessage);
        broadcast(ZoneStates{hostLevel, hours, {news.begin() + static_cast<std::ptrdiff_t>(at), news.begin() + static_cast<std::ptrdiff_t>(end)}});
    }
    return news.size();
}

void HostSession::sendZonesTo(Peer& peer) {
    ZoneStates part{zoneHostLevel_, zoneHours_, {}};
    for (const auto& [id, z] : zones_) {
        part.zones.push_back(z);
        if (part.zones.size() >= kMaxZonesPerMessage) {
            sendTo(peer, part);
            part.zones.clear();
        }
    }
    if (!part.zones.empty() || (zones_.empty() && zoneHostLevel_)) sendTo(peer, part);
    PlaceStates places;
    for (const auto& [location, cleared] : places_) {
        places.places.push_back({location, cleared});
        if (places.places.size() >= kMaxPlacesPerMessage) {
            sendTo(peer, places);
            places.places.clear();
        }
    }
    if (!places.places.empty()) sendTo(peer, places);
}

std::size_t HostSession::sendPlaces(const std::vector<PlaceState>& places) {
    std::vector<PlaceState> news;
    for (const auto& p : places) {
        if (!p.location) continue;
        const auto it = places_.find(p.location);
        if (it != places_.end() && it->second == p.cleared) continue;
        if (it == places_.end() && places_.size() >= 8000) continue;
        places_[p.location] = p.cleared;
        news.push_back(p);
    }
    for (std::size_t at = 0; at < news.size(); at += kMaxPlacesPerMessage) {
        const auto end = (std::min)(news.size(), at + kMaxPlacesPerMessage);
        broadcast(PlaceStates{{news.begin() + static_cast<std::ptrdiff_t>(at), news.begin() + static_cast<std::ptrdiff_t>(end)}});
    }
    return news.size();
}

void HostSession::sendNpcLoot(const NpcLoot& loot) {
    if (loot.actor) broadcast(loot);
}

bool HostSession::noteFate(const ActorFate& f) {
    if (!f.actor) return false;
    const auto it = fates_.find(f.actor);
    if (!f.dead) {
        if (it == fates_.end()) return false;
        fates_.erase(it);
        return true;
    }
    if (it != fates_.end()) return false;
    if (fates_.size() >= 20000) fates_.clear();  // a very long session: start the list over
    fates_[f.actor] = f;
    return true;
}

bool HostSession::sendFate(std::uint32_t actor, bool dead, bool party) {
    const ActorFate f{kHostPlayer, actor, dead, party};
    if (!noteFate(f)) return false;
    broadcast(f);
    return true;
}

void HostSession::setStewardRules(bool on, stewards::Rules rules) {
    stewardsOn_ = on;
    stewardRules_ = rules;
}

void HostSession::dropNpcsOf(PlayerId owner) {
    if (owner == kHostPlayer) return;
    for (const auto& e : registry_.list(EntityKind::Npc)) {
        if (e.owner != owner || !claimed_.count(e.id)) continue;
        claimed_.erase(e.id);
        registry_.remove(e.id);
        remote_.erase(e.id);
        broadcast(NpcGone{e.id});
    }
}

void HostSession::electStewards() {
    if (!stewardsOn_) return;
    std::vector<stewards::Where> where;
    {
        stewards::Where w{kHostPlayer, 0, ownPos_, haveOwnPos_};
        if (const auto a = area_.find(kHostPlayer); a != area_.end()) w.area = a->second;
        where.push_back(w);
    }
    for (const auto& [c, p] : peers_) {
        if (p.id == kNoPlayer) continue;
        stewards::Where w{p.id, 0, {}, false};
        if (const auto a = area_.find(p.id); a != area_.end()) w.area = a->second;
        if (const auto r = remote_.find(p.avatar); r != remote_.end())
            if (const auto newest = r->second.newestTick())
                if (const auto st = r->second.sample(static_cast<double>(*newest), 0.0)) w.pos = st->pos, w.hasPos = true;
        where.push_back(w);
    }
    auto now = stewards::elect(where, stewards_, stewardRules_);
    if (now == stewards_) return;
    std::string text;
    for (const auto& s : now)
        if (s.player != kHostPlayer)
            text += std::format("{}player {}: {}", text.empty() ? "" : ", ", static_cast<int>(s.player),
                                s.steward == kHostPlayer ? std::string("the host's game")
                                : s.steward == s.player  ? std::string("its own game")
                                                         : std::format("player {}'s game", static_cast<int>(s.steward)));
    log(LogLevel::Info, std::format("host: whose game runs the NPCs around each guest: {}", text.empty() ? "nobody is here" : text));
    stewards_ = std::move(now);
    // A guest that is no longer its own steward gives up what it ran.
    for (const auto& s : stewards_)
        if (s.player != kHostPlayer && s.steward != s.player) dropNpcsOf(s.player);
    broadcast(Stewards{stewards_});
    if (cb_.onStewards) cb_.onStewards(Stewards{stewards_});
}

void HostSession::sendMutation(std::uint32_t actor, std::uint32_t spell) {
    if (!actor || mutated_.count(actor)) return;
    if (mutated_.size() >= 5000) mutated_.clear();
    mutated_[actor] = spell;
    broadcast(Mutation{actor, spell});
}

void HostSession::sendLockState(std::uint32_t ref, bool locked) {
    if (!ref) return;
    const LockState l{kHostPlayer, ref, locked};
    noteLockState(l);
    broadcast(l);
}

void HostSession::sendOpenState(std::uint32_t ref, bool open) {
    if (!ref) return;
    const OpenState o{kHostPlayer, ref, open};
    noteOpenState(o);
    broadcast(o);
}

void HostSession::sendTriggerRan(std::uint32_t trigger, std::uint8_t slot, PlayerId who) {
    if (trigger && slot <= 1) broadcast(TriggerEnter{who, trigger, slot});
}

void HostSession::sendContainer(std::uint32_t container, std::uint32_t item, std::int32_t count) {
    if (!container || !item || !count) return;
    const ContainerChange c{kHostPlayer, container, item, count};
    noteContainer(c);
    broadcast(c);
}

std::size_t HostSession::sendShots(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts) {
    std::size_t count = 0;
    auto packets = shotLedger_.outgoing(shots, impacts, [&](NetId id) { return registry_.isOwner(id, kHostPlayer); },
                                        now_, count);
    for (auto& p : packets) {
        broadcast(p);
        if (cfg_.eventRepeat > 0) {
            p.fast = true;
            broadcast(p);
        }
    }
    return count;
}

std::optional<double> HostSession::playbackTick(NetId id, double nowTick) const {
    const auto it = remote_.find(id);
    return it == remote_.end() ? std::nullopt : it->second.playbackTick(nowTick);
}

// ---- shared helpers ---------------------------------------------------------------------

std::vector<SnapshotBatch> batchWithRepeats(const std::vector<ActorState>& states,
                                            std::unordered_map<NetId, std::deque<ActorState>>& past, int repeat) {
    constexpr std::size_t kPerPacket = 20;  // about a kilobyte: under one network packet
    repeat = std::clamp(repeat, 0, 3);
    std::vector<SnapshotBatch> out;
    const auto add = [&](const ActorState& s) {
        if (out.empty() || out.back().states.size() >= kPerPacket) out.emplace_back();
        out.back().states.push_back(s);
    };
    for (const auto& s : states) {
        auto& old = past[s.id];
        while (old.size() > static_cast<std::size_t>(repeat)) old.pop_front();
        for (const auto& o : old)
            if (o.tick < s.tick) add(o);
        add(s);
        if (old.empty() || old.back().tick < s.tick) old.push_back(s);
        while (old.size() > static_cast<std::size_t>(repeat)) old.pop_front();
    }
    return out;
}

AnimEvent EventRepeater::stamp(AnimEvent ev, Tick, int copies) {
    ev.seq = ++nextSeq_[ev.actor];
    ev.fast = false;
    if (copies > 0) {
        AnimEvent copy = ev;
        copy.fast = true;
        owed_.emplace_back(std::move(copy), copies);
    }
    (void)firstTime(ev);  // our own: a copy relayed back is not new
    return ev;
}

std::vector<AnimEvent> EventRepeater::due() {
    std::vector<AnimEvent> out;
    for (auto& [ev, left] : owed_) {
        out.push_back(ev);
        --left;
    }
    std::erase_if(owed_, [](const auto& e) { return e.second <= 0; });
    return out;
}

bool EventRepeater::firstTime(const AnimEvent& ev) {
    auto& s = seen_[ev.actor];
    for (std::size_t i = 0; i < s.count; ++i)
        if (s.seqs[i] == ev.seq) return false;
    s.seqs[s.next] = ev.seq;
    s.next = (s.next + 1) % s.seqs.size();
    s.count = std::min(s.count + 1, s.seqs.size());
    return true;
}

void ShotLedger::stamp(Shot& shot) {
    shot.seq = ++nextSeq_[shot.shooter];
    (void)firstTime(shot);  // our own: a copy relayed back is not new
}

bool ShotLedger::firstTime(NetId shooter, std::uint32_t key) {
    auto& s = seen_[shooter];
    for (std::size_t i = 0; i < s.count; ++i)
        if (s.keys[i] == key) return false;
    s.keys[s.next] = key;
    s.next = (s.next + 1) % s.keys.size();
    s.count = std::min(s.count + 1, s.keys.size());
    return true;
}

bool ShotLedger::firstTime(const Shot& shot) { return firstTime(shot.shooter, shot.seq); }
bool ShotLedger::firstTime(const ShotImpact& impact) {
    return firstTime(impact.shooter, 0x80000000u | (static_cast<std::uint32_t>(impact.index) << 16) | impact.seq);
}

void ShotLedger::forget(NetId shooter) {
    nextSeq_.erase(shooter);
    seen_.erase(shooter);
}

std::vector<Shots> ShotLedger::outgoing(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts,
                                        const std::function<bool(NetId)>& ours, Tick now, std::size_t& count) {
    std::vector<Shots> out;
    count = 0;
    const auto room = [&]() -> Shots& {
        if (out.empty() || out.back().shots.size() >= kMaxBatchShots || out.back().impacts.size() >= kMaxBatchShots)
            out.emplace_back();
        return out.back();
    };
    for (auto& s : shots) {
        if (!ours(s.shooter)) continue;
        if (!s.tick) s.tick = now;
        stamp(s);
        room().shots.push_back(s);
        ++count;
    }
    for (const auto& h : impacts) {
        if (!ours(h.shooter)) continue;
        (void)firstTime(h);
        room().impacts.push_back(h);
        ++count;
    }
    return out;
}

Shots ShotLedger::fresh(const Shots& in, const std::function<bool(NetId)>& allowed) {
    Shots out;
    for (const auto& s : in.shots)
        if (allowed(s.shooter) && firstTime(s)) out.shots.push_back(s);
    for (const auto& h : in.impacts)
        if (allowed(h.shooter) && firstTime(h)) out.impacts.push_back(h);
    return out;
}

void EventRepeater::forget(NetId actor) {
    nextSeq_.erase(actor);
    seen_.erase(actor);
    std::erase_if(owed_, [actor](const auto& e) { return e.first.actor == actor; });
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
