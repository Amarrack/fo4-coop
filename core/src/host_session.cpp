#include <algorithm>
#include <cmath>
#include <format>

#include <chrono>
#include <random>
#include <span>
#include <utility>

#include "wp/bitstream.h"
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
        case RejectReason::DlcMismatch: return "the players own different DLC";
    }
    return "unknown";
}

namespace {
// Session numbers and seat keys: not secrets, only unlikely to repeat.
std::uint64_t randomKey() {
    static std::mt19937_64 gen{std::random_device{}() ^
                               static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
    std::uint64_t k = 0;
    while (!k) k = gen();
    return k;
}
}  // namespace

HostSession::HostSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb)
    : transport_(transport), cfg_(std::move(cfg)), cb_(std::move(cb)) {}

bool HostSession::start(std::uint16_t port) {
    if (!transport_.listen(port)) {
        log(LogLevel::Error, std::format("host: could not listen on port {}", port));
        return false;
    }
    avatar_ = registry_.create(EntityKind::PlayerAvatar, self_);
    if (!sessionId_) sessionId_ = cfg_.sessionId ? cfg_.sessionId : randomKey();
    if (!ownKey_) ownKey_ = randomKey();
    if (adoptedLook_) publishAppearance(*std::exchange(adoptedLook_, std::nullopt));
    if (adoptedGear_) publishEquipment(*std::exchange(adoptedGear_, std::nullopt));
    log(LogLevel::Info, std::format("host: listening on port {}, protocol {}, game {}, mod {}, load order {:016X}, "
                                    "difficulty {}, host avatar {}, session {:016X}, we are player {}",
                                    port, kProtocolVersion, cfg_.gameVersion, cfg_.modVersion, cfg_.loadOrderHash,
                                    static_cast<int>(cfg_.difficulty), avatar_, sessionId_, static_cast<int>(self_)));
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
                peers_[ev.conn] = Peer{ev.conn, kNoPlayer, {}, kInvalidNetId, now_, LinkMeter{}, {}};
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
    votes_.setLimit(cfg_.voteLimit);
    tellVotes(votes_.update(now_, votersNow()));

    // The heir's copy of what we keep, when it changed.
    if (heir_ != kNoPlayer && !handedOver_ && now_ - lastBackup_ >= cfg_.backupEvery) sendBackup(false);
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

    if (auto* again = std::get_if<Hello>(&*msg)) {
        // A Hello from a player we hold as connected: its game lost us and came back over the
        // same link before we noticed (Steam names a link by the player, so there is no new
        // connection to tell us). It left and is back in one step.
        const ConnId conn = peer.conn;
        const Hello hello = *again;
        log(LogLevel::Info, std::format("host: player {} says Hello again on connection {}: it lost us and is back",
                                        static_cast<int>(peer.id), conn));
        onLeave(conn);
        peers_[conn] = Peer{conn, kNoPlayer, {}, kInvalidNetId, now_, LinkMeter{}, {}};
        onHello(peers_[conn], hello);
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
        missed(*reward, peer.id);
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
    } else if (auto* check = std::get_if<StateCheck>(&*msg)) {
        std::erase_if(check->entries, [](const StateEntry& e) { return !e.ref || e.ref >= 0xFF000000u; });
        if (check->entries.empty()) return;
        if (cb_.onStateCheck) cb_.onStateCheck(peer.id, *check);
        else answerStateCheck(peer.id, *check, {});
    } else if (auto* vote = std::get_if<PartyVote>(&*msg)) {
        // A player speaks for itself only; opening and closing a vote is the host's.
        if (vote->step == VoteStep::Ask) {
            log(LogLevel::Info, std::format("host: player {} asks for a party vote on quest {:08X} stage {}",
                                            static_cast<int>(peer.id), vote->quest, vote->stage));
            tellVotes(votes_.ask(peer.id, vote->quest, vote->stage, now_, votersNow()));
        } else if (vote->step == VoteStep::Cast) {
            tellVotes(votes_.cast(peer.id, vote->id, vote->value != 0, now_, votersNow()));
        }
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
    } else if (auto* ally = std::get_if<AllyEvent>(&*msg)) {
        // Who can't die is the host's word alone; so is what its companions carry.
        if (!validAllyEvent(*ally) || ally->kind == AllyKind::Standing) return;
        if (ally->kind == AllyKind::Inventory && ally->value != 0) return;
        ally->player = peer.id;           // a player speaks for itself only
        ally->items.clear();
        if (cb_.onAllyEvent) cb_.onAllyEvent(*ally);
        // A wish is for the host only; what a player did to a creature is everyone's.
        if (ally->kind == AllyKind::Effect) broadcast(*ally, peer.id);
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
    } else if (auto* wear = std::get_if<SuitWear>(&*msg)) {
        wear->player = peer.id;           // a player speaks for itself only
        if (wear->pieces.size() > kMaxSuitPieces) wear->pieces.resize(kMaxSuitPieces);
        if (wear->core > 100) wear->core = kNoCore;
        suits_[peer.id] = *wear;
        if (cb_.onSuitWear) cb_.onSuitWear(*wear);
        broadcast(*wear, peer.id);
    } else if (auto* paper = std::get_if<Paper>(&*msg)) {
        if (!validPaper(*paper)) return;
        paper->player = peer.id;          // a player speaks for itself only
        if (!notePaper(*paper)) return;
        log(LogLevel::Info, std::format("host: player {} {} holotape or note {:08X}{}; the party is told ({} found so far)",
                                        static_cast<int>(peer.id), paper->what == PaperWhat::Read ? "played or read" : "found",
                                        paper->item, paper->ref ? std::format(" (world copy {:08X})", paper->ref) : std::string(),
                                        paperIds_.size()));
        if (cb_.onPaper) cb_.onPaper(*paper);
        broadcast(*paper, peer.id);
    } else if (auto* status = std::get_if<PlayerStatus>(&*msg)) {
        const auto told = tidyStatus(std::move(*status), peer.id);  // a player speaks for itself only
        status_[peer.id] = told;
        if (cb_.onPlayerStatus) cb_.onPlayerStatus(told);
        broadcast(told, peer.id);
    } else if (auto* combat = std::get_if<CombatFx>(&*msg)) {
        combat->player = peer.id;            // a player speaks for itself only
        if (!validCombatFx(*combat)) return;
        if (cb_.onCombatFx) cb_.onCombatFx(*combat);
        broadcast(*combat, peer.id);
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
    } else if (auto* trade = std::get_if<Trade>(&*msg)) {
        trade->from = peer.id;            // a player speaks for itself only
        stepTrade(std::move(*trade));
    } else if (auto* ping = std::get_if<PartyPing>(&*msg)) {
        ping->player = peer.id;           // a player speaks for itself only
        if (cb_.onPartyPing) cb_.onPartyPing(*ping);
        broadcast(*ping, peer.id);
    } else if (auto* hazard = std::get_if<HazardSpawn>(&*msg)) {
        hazard->player = peer.id;         // a player speaks for itself only
        if (cb_.onHazard) cb_.onHazard(*hazard);
        broadcast(*hazard, peer.id);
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
        if (target->owner == self_) {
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
    const auto ourDlc = dlcMask(cfg_.loadOrder);
    if (!cfg_.loadOrder.plugins.empty()) {
        if (const auto why = dlcRefusal(ourDlc, hello.dlc, cfg_.dlcRule); !why.empty()) {
            log(LogLevel::Info, std::format("host: '{}' has other DLC than we do (ours: {}; theirs: {}) and dlc_rule = {} "
                                            "doesn't allow it",
                                            hello.name, dlcList(ourDlc), dlcList(hello.dlc), static_cast<int>(cfg_.dlcRule)));
            return reject(peer, RejectReason::DlcMismatch, why);
        }
        if (ourDlc != hello.dlc)
            log(LogLevel::Warn, std::format("host: '{}' joins with other DLC than ours (ours: {}; theirs: {}); allowed by "
                                            "dlc_rule = {}. What their game lacks they cannot see",
                                            hello.name, dlcList(ourDlc), dlcList(hello.dlc), static_cast<int>(cfg_.dlcRule)));
    }

    // Whose seat? Someone who was in this session before and shows the seat's key is the
    // same player again; anyone else gets a free one.
    PlayerId slot = kNoPlayer;
    bool back = false;
    if (hello.session == sessionId_ && hello.key) {
        for (const auto& [id, seat] : seats_)
            if (seat.key == hello.key && id != self_) slot = id;
        if (slot != kNoPlayer) {
            back = true;
            if (Peer* old = peerByPlayer(slot)) {
                // The connection we still held for that player is dead; it only hasn't timed out yet.
                const ConnId oldConn = old->conn;
                log(LogLevel::Info, std::format("host: player {} is back on connection {} before its old connection {} "
                                                "timed out; dropping the old one",
                                                static_cast<int>(slot), peer.conn, oldConn));
                transport_.disconnect(oldConn);
                onLeave(oldConn);  // `peer` stays valid: erasing leaves the map's other elements where they are
            }
        } else if (hello.was != kNoPlayer && hello.was < kMaxPlayers && hello.was != self_ && !seats_.count(hello.was)) {
            // Our session, but we have no record of the seat (we took the session over without
            // a copy of the old host's seats): the player keeps the id it had.
            slot = hello.was;
            Seat seat;
            seat.key = hello.key;
            seat.order = ++seatOrder_;
            seat.collectedTold = collected_.size();
            seat.questsTold = quests_.size();
            seats_[slot] = std::move(seat);
            back = true;
        }
    }
    if (slot == kNoPlayer) {
        for (PlayerId id = 0; id < kMaxPlayers; ++id)
            if (id != self_ && !seats_.count(id)) { slot = id; break; }
        if (slot == kNoPlayer) {
            // Every seat is taken or kept for someone: the one whose player has been gone
            // longest makes room.
            for (const auto& [id, seat] : seats_)
                if (id != self_ && !peerByPlayer(id) && (slot == kNoPlayer || seat.leftAt < seats_[slot].leftAt)) slot = id;
            if (slot != kNoPlayer) {
                log(LogLevel::Info, std::format("host: the seat kept for '{}' (player {}) goes to a new player",
                                                seats_[slot].name, static_cast<int>(slot)));
                seats_.erase(slot);
            }
        }
        if (slot == kNoPlayer) return reject(peer, RejectReason::SessionFull, "");
        Seat seat;
        seat.key = randomKey();
        seat.order = ++seatOrder_;
        seats_[slot] = std::move(seat);
    }
    Seat& seat = seats_[slot];
    // Its game went on running while it was away: it has all it was told up to then.
    const bool resumed = hello.resume && hello.session == sessionId_ && back;
    // Its game ran on, but we can't know what it was told (not our session's seat): tell it
    // how things stand, but not the sums of what went into and out of containers, which
    // its game would add a second time.
    const bool ranOn = hello.resume && !resumed;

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
    seat.name = name;
    peer.avatar = registry_.create(EntityKind::PlayerAvatar, slot);
    peer.reach = cfg_.handover ? transport_.peerAddress(peer.conn, hello.listenPort) : std::string();

    Welcome w;
    w.yourId = slot;
    w.yourAvatar = peer.avatar;
    w.hostTick = now_;
    w.difficulty = cfg_.difficulty;
    w.hostId = self_;
    w.session = sessionId_;
    w.key = seat.key;
    w.resumed = resumed;
    w.dlc = ourDlc;
    w.dlcRule = static_cast<std::uint8_t>(cfg_.dlcRule);
    w.plugins = cfg_.loadOrder.plugins;
    w.players.push_back({self_, cfg_.playerName});
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != slot) w.players.push_back({p.id, p.name});
    sendTo(peer, w);

    // Tell the newcomer where everyone's avatar is, and about NPCs not owned by the host.
    sendTo(peer, PlayerJoined{{self_, cfg_.playerName}, avatar_});
    for (auto& [c, p] : peers_)
        if (p.id != kNoPlayer && p.id != slot) sendTo(peer, PlayerJoined{{p.id, p.name}, p.avatar});

    broadcast(PlayerJoined{{slot, peer.name}, peer.avatar}, slot);
    log(LogLevel::Info, std::format("host: '{}' {} as player {}, avatar {}; {} players now{}", peer.name,
                                    back ? "is back" : "joined", static_cast<int>(slot), peer.avatar, players().size(),
                                    resumed  ? "; its game ran on, so it is told only what it missed"
                                    : ranOn  ? "; its game ran on in a session we have no record of"
                                    : back   ? "; its game was started again, so it is told everything"
                                             : ""));
    if (cb_.onPlayerJoined) cb_.onPlayerJoined({slot, peer.name}, peer.avatar);

    // The actors of the host's world that are being mirrored right now.
    for (const auto& e : registry_.list(EntityKind::Npc))
        if (e.owner == self_ && e.formId) sendTo(peer, NpcSpawn{e.id, e.formId, e.baseForm});

    // How everyone already here looks and what they carry.
    for (const auto& [id, a] : appearance_) sendTo(peer, a);
    for (const auto& [id, e] : equipment_) sendTo(peer, e);

    // The sky and the clock of the host's world.
    if (world_) sendTo(peer, *world_);

    // Which co-op game this is (the newcomer's game checks its save against it).
    if (campaign_.campaign) {
        auto mark = campaign_;
        mark.saved = false;
        sendTo(peer, mark);
    }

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

    // What was taken out of and put into the world's containers before this player came;
    // for one whose game ran on, only what happened while it was away.
    if (resumed) {
        for (const auto& [key, count] : seat.containers)
            if (count != 0) sendTo(peer, ContainerChange{kNoPlayer, key.first, key.second, count});
        // Rewards the others were handed meanwhile.
        for (const auto& r : seat.rewards) sendTo(peer, r);
    } else if (!ranOn) {
        for (const auto& [key, count] : containers_)
            if (count != 0) sendTo(peer, ContainerChange{kNoPlayer, key.first, key.second, count});
    }

    // Every magazine and bobblehead the party has: the newcomer gets what they give too.
    // (One whose game ran on has all up to where it dropped out.)
    const std::size_t collectedFrom = resumed ? std::min(seat.collectedTold, collected_.size()) : 0;
    for (std::size_t i = collectedFrom; i < collected_.size(); ++i) sendTo(peer, collected_[i]);
    // How the party's quests moved on this session: the newcomer's game catches up.
    const std::size_t questsFrom = resumed ? std::min(seat.questsTold, quests_.size()) : 0;
    for (std::size_t i = questsFrom; i < quests_.size(); ++i) {
        auto q = quests_[i];
        q.late = true;
        sendTo(peer, q);
    }
    seat.containers.clear();
    seat.rewards.clear();
    seat.leftAt = 0;
    // Bounties and how the factions stand, as the host's game and the party left them.
    for (auto [key, f] : factionStates_) {
        f.player = kNoPlayer;
        sendTo(peer, f);
    }
    // How enemies scale with the party's size in this session.
    sendTo(peer, partyScaling_);
    // A vote that is open right now: the newcomer may answer too.
    if (auto open = votes_.open(now_)) sendTo(peer, *open);
    // Doors, fridges and lids players opened (or closed again) before this player came.
    // Who has a light on, which chems are at work in whom, whose time is slowed.
    for (const auto& [id, fx] : fx_)
        if (id != peer.id) sendTo(peer, fx);
    // Who is in power armor, with which pieces and how much fusion core left.
    for (const auto& [id, wear] : suits_)
        if (id != peer.id) sendTo(peer, wear);
    // Every holotape and note the party has: the newcomer gets a copy of each.
    for (auto p : papers_) {
        p.player = kNoPlayer;
        sendTo(peer, p);
    }
    // Whose limbs are crippled, who is irradiated, addicted or ill, and who holds which perks.
    for (const auto& [id, status] : status_)
        if (id != peer.id) sendTo(peer, status);
    // Limbs that came off and legendary enemies that mutated before this player came.
    for (const auto& [actor, limbs] : limbsOff_) sendTo(peer, LimbsOff{kNoPlayer, actor, limbs});
    for (const auto& [actor, spell] : mutated_) sendTo(peer, Mutation{actor, spell});
    // Locks first: a gate is unlocked before it swings open.
    for (const auto& [form, value] : worldValues_) sendTo(peer, StoryEvent{kNoPlayer, StoryKind::WorldValue, form, 0, value});
    for (const auto& [ref, locked] : lockStates_) sendTo(peer, LockState{kNoPlayer, ref, locked});
    for (const auto& [ref, open] : openStates_) sendTo(peer, OpenState{kNoPlayer, ref, open});
    // Mines that are gone, fixtures switched on or off, turrets switched off or turned.
    for (const auto& [key, sw] : switches_) sendTo(peer, sw);
    // Who can't die, and which companion follows whom.
    for (const auto& [key, e] : allies_) sendTo(peer, e);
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

    // Who takes the session over if we leave.
    pickHeir();
    if (heir_ != kNoPlayer) sendTo(peer, Succession{heir_, heirAddress_});
    // The game of someone who is back tells it the containers around the players again:
    // ours are the truth.
    if ((resumed || ranOn) && cb_.onCatchUp) cb_.onCatchUp(slot);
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
    // Who can't die, and which companion follows whom.
    for (const auto& [key, e] : allies_) sendTo(peer, e);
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

void HostSession::deliverTrades(const std::vector<TradeDesk::Out>& out) {
    for (const auto& o : out) {
        if (o.to == kHostPlayer) {
            if (cb_.onTrade) cb_.onTrade(o.msg);
        } else if (Peer* p = peerByPlayer(o.to)) {
            sendTo(*p, o.msg);
        }
    }
}

void HostSession::stepTrade(Trade t) {
    // Asking someone who isn't in the session: the asker's window closes.
    if (t.step == TradeStep::Ask && t.to != kHostPlayer && !peerByPlayer(t.to)) {
        Trade no;
        no.from = t.to;
        no.to = t.from;
        no.step = TradeStep::Cancel;
        deliverTrades({{t.from, no}});
        return;
    }
    const auto step = t.step;
    const auto from = t.from;
    const auto out = trades_.step(std::move(t));
    if (step == TradeStep::Ready && out.size() == 3)
        log(LogLevel::Info, std::format("host: trade between player {} and player {} done ({} and {} kinds of items)",
                                        static_cast<int>(from), static_cast<int>(out[0].to), out[1].msg.gives.size(),
                                        out[1].msg.items.size()));
    deliverTrades(out);
}

void HostSession::sendTrade(Trade trade) {
    trade.from = kHostPlayer;
    stepTrade(std::move(trade));
}

void HostSession::sendPartyPing(PartyPing ping) {
    if (!validPingKind(ping.kind)) return;
    ping.player = kHostPlayer;
    broadcast(ping);
}

void HostSession::sendHazard(HazardSpawn hazard) {
    hazard.player = kHostPlayer;
    if (validHazard(hazard)) broadcast(hazard);
}

void HostSession::sendThrown(Thrown thrown) {
    if (!thrown.number || !validThrowPhase(thrown.phase)) return;
    thrown.player = self_;
    broadcast(thrown);
}

bool HostSession::sendWorkshop(WorkshopChange change) {
    change.player = self_;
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
    for (NetId moved : registry_.releasePlayer(id, self_)) {
        log(LogLevel::Info, std::format("host: {} goes back to the host (its owner left)", moved));
        broadcast(OwnershipChange{moved, self_});
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(moved, self_);
    }
    // Its seat is kept: from here on we note what it misses.
    if (auto seat = seats_.find(id); seat != seats_.end()) {
        seat->second.leftAt = now_;
        seat->second.collectedTold = collected_.size();
        seat->second.questsTold = quests_.size();
        seat->second.containers.clear();
        seat->second.rewards.clear();
    }
    broadcast(PlayerLeft{id});
    if (cb_.onPlayerLeft) cb_.onPlayerLeft(id);
    deliverTrades(trades_.playerLeft(id));
    pickHeir();
    tellVotes(votes_.left(id, now_, votersNow()));
    area_.erase(id);
    fx_.erase(id);
    suits_.erase(id);
    status_.erase(id);
    // The one who left may have been the last one standing.
    down_.erase(id);
    referees_.erase(id);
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
    if (!registry_.isOwner(s.id, self_)) return;
    if (s.id == avatar_) ownPos_ = s.pos, haveOwnPos_ = true;
    broadcast(ActorSnapshot{s});
}

NetId HostSession::spawnNpc(std::uint32_t formId) {
    if (auto existing = registry_.findByForm(formId)) return *existing;
    return registry_.create(EntityKind::Npc, self_, formId);
}

NetId HostSession::trackNpc(std::uint32_t refForm, std::uint32_t baseForm) {
    if (auto existing = registry_.findByForm(refForm)) {
        // A guest ran it as the steward of its area, and now our own game has it: ours counts.
        if (const auto* e = registry_.find(*existing); e && e->kind == EntityKind::Npc && e->owner != self_) {
            log(LogLevel::Info, std::format("host: actor {:08X} (net id {}) was run by player {}; our own game has it now and takes over",
                                            refForm, *existing, static_cast<int>(e->owner)));
            remote_.erase(*existing);
            claimed_.erase(*existing);
            transferOwnership(*existing, self_);
        }
        return *existing;
    }
    const NetId id = registry_.create(EntityKind::Npc, self_, refForm, baseForm);
    broadcast(NpcSpawn{id, refForm, baseForm});
    return id;
}

bool HostSession::untrackNpc(NetId id) {
    const auto* e = registry_.find(id);
    if (!e || e->kind != EntityKind::Npc || e->owner != self_) return false;
    registry_.remove(id);
    sentPast_.erase(id);
    broadcast(NpcGone{id});
    return true;
}

bool HostSession::transferOwnership(NetId id, PlayerId to) {
    if (to != self_ && !peerByPlayer(to)) return false;
    if (!registry_.setOwner(id, to)) return false;
    log(LogLevel::Info, std::format("host: {} now simulated by player {}", id, static_cast<int>(to)));
    broadcast(OwnershipChange{id, to});
    if (cb_.onOwnershipChange) cb_.onOwnershipChange(id, to);
    return true;
}

InteractResult HostSession::interact(const InteractRequest& req) {
    InteractResult res = decide(req, self_);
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
    if (!registry_.isOwner(hit.attacker, self_)) return;
    const auto* target = registry_.find(hit.target);
    if (!target) return;
    if (target->owner == self_) {
        if (cb_.onHit) cb_.onHit(hit);
    } else if (Peer* owner = peerByPlayer(target->owner)) {
        sendTo(*owner, hit);
    }
}

void HostSession::sendChat(const std::string& text) { broadcast(Chat{self_, text}); }

bool HostSession::sendAnimEvent(NetId actor, const std::string& name, Tick tick) {
    if (name.empty() || !registry_.isOwner(actor, self_)) return false;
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
        if (registry_.isOwner(s.id, self_)) own.push_back(s);
    }
    const auto batches = batchWithRepeats(own, sentPast_, cfg_.snapshotRepeat);
    for (const auto& b : batches) broadcast(b);
    return batches.size();
}

void HostSession::sendObjects(std::vector<ObjectState> objects, bool rest) {
    for (auto& o : objects) o.owner = self_;
    noteObjects(objects);
    for (std::size_t i = 0; i < objects.size(); i += kMaxBatchObjects) {
        std::vector<ObjectState> part(objects.begin() + static_cast<std::ptrdiff_t>(i),
                                      objects.begin() + static_cast<std::ptrdiff_t>(std::min(objects.size(), i + kMaxBatchObjects)));
        if (rest) broadcast(ObjectRest{std::move(part)});
        else broadcast(ObjectMoves{std::move(part)});
    }
}

void HostSession::setArea(std::uint32_t area) { setAreaOf(self_, area); }

void HostSession::setAreaOf(PlayerId id, std::uint32_t area) {
    if (const auto it = area_.find(id); it != area_.end() && it->second == area) return;
    area_[id] = area;
    log(LogLevel::Info, std::format("host: player {} is in area {:08X} now", static_cast<int>(id), area));
    broadcast(PlayerArea{id, area}, id);
    if (id != self_ && cb_.onArea) cb_.onArea(PlayerArea{id, area});
}

void HostSession::setLife(bool down) { setLifeOf(self_, down); }

void HostSession::setLifeOf(PlayerId id, bool down) {
    if ((down_.count(id) != 0) == down) return;
    if (down) down_.insert(id);
    else down_.erase(id);
    if (!down) wipeAsked_ = false;
    log(LogLevel::Info, std::format("host: player {} is {}; {} of {} players down", static_cast<int>(id),
                                    down ? "DOWN" : "up again", down_.size(), players().size()));
    broadcast(PlayerLife{id, down}, id);
    if (id != self_ && cb_.onLife) cb_.onLife(PlayerLife{id, down});
    checkWipe();
}

void HostSession::checkWipe() {
    if (wipeAsked_ || !down_.count(self_)) return;
    for (const auto& [c, p] : peers_)
        if (p.id != kNoPlayer && !down_.count(p.id)) return;
    wipeAsked_ = true;
    log(LogLevel::Info, std::format("host: all {} players are down: the party respawns", players().size()));
    if (cb_.onWipe) cb_.onWipe();
}

bool HostSession::useStimpak(PlayerId target) { return decideStimpak(self_, target); }

bool HostSession::decideStimpak(PlayerId by, PlayerId target) {
    const bool known = target == self_ || peerByPlayer(target) != nullptr;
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
        MapMarkers news{self_, noteMarkers({markers.begin() + at, markers.begin() + end})};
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
    if (hours > 0.f && validTimeSkip(TimeSkip{self_, TimeSkipPhase::Asked, hours, 0, 0})) noteTimeSkip(self_, hours);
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
    bool all = skipAsk_->yes.count(self_) != 0;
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
    const ObjectGone g{owner == kNoPlayer ? self_ : owner, ref};
    if (owner == kNoPlayer) noteGone(g);  // the host's own: of the world, or its own drop
    broadcast(g);
}

void HostSession::sendContents(ContainerContents contents) {
    if (!contents.container) return;
    if (contents.from == kNoPlayer) contents.from = self_;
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
    const Collected got{before ? kNoPlayer : self_, item, ref};
    if (!noteCollected(got)) return false;
    broadcast(got);
    return true;
}

void HostSession::sendRadio(const RadioLine& line) {
    if (line.scene && line.topic) broadcast(line);
}

void HostSession::sendKillXp(std::uint32_t actor, std::uint16_t xp) {
    if (actor && xp && xp <= kMaxKillXp) broadcast(KillXp{self_, actor, xp});
}

void HostSession::sendCampaign(std::uint64_t campaign, const std::string& hostName, bool saved) {
    if (!campaign) return;
    campaign_.campaign = campaign;
    campaign_.hostName = hostName.substr(0, 32);
    campaign_.saved = saved;
    if (saved) ++campaign_.serial;
    broadcast(campaign_);
}

void HostSession::sendEncounter(const Encounter& encounter) {
    if (encounter.quest) broadcast(encounter);
}

void HostSession::sendQuestReward(std::uint32_t item, std::uint32_t count, std::uint32_t quest) {
    const QuestReward r{self_, item, count, quest};
    if (!validQuestReward(r)) return;
    missed(r, self_);
    broadcast(r);
}

void HostSession::sendNpcGear(const NpcGear& gear) {
    if (gear.npc != kInvalidNetId) broadcast(gear);
}

bool HostSession::noteQuest(const QuestProgress& q) {
    const auto key = std::make_tuple(q.quest, static_cast<std::uint8_t>(q.what), q.value);
    auto it = questHeard_.find(key);
    if (it != questHeard_.end() && now_ - it->second < kQuestRepeatTicks) return false;
    questHeard_[key] = now_;
    questsMoved_.insert(q.quest);
    if (quests_.size() < kMaxQuestRecord) quests_.push_back(q);
    return true;
}

bool HostSession::sendQuest(std::uint32_t quest, QuestChange what, std::uint16_t value) {
    if (!quest || !validQuestChange(what)) return false;
    const QuestProgress q{self_, quest, what, value, false};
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
    const Destruction d{self_, ref, stage};
    if (noteDestruction(d)) broadcast(d);
}

void HostSession::noteContainer(const ContainerChange& c) {
    if (containers_.size() < 20000 || containers_.count({c.container, c.item})) containers_[{c.container, c.item}] += c.count;
    // Whoever is away right now hears it when back.
    for (auto& [id, seat] : seats_)
        if (id != self_ && !peerByPlayer(id) && (seat.containers.size() < 20000 || seat.containers.count({c.container, c.item})))
            seat.containers[{c.container, c.item}] += c.count;
}

void HostSession::missed(const QuestReward& r, PlayerId by) {
    for (auto& [id, seat] : seats_)
        if (id != self_ && id != by && !peerByPlayer(id) && seat.rewards.size() < 500) seat.rewards.push_back(r);
}

void HostSession::noteOpenState(const OpenState& o) {
    if (openStates_.size() < 20000 || openStates_.count(o.ref)) openStates_[o.ref] = o.open;
}

std::optional<std::uint16_t> HostSession::rememberedState(StateKind kind, std::uint32_t ref) const {
    switch (kind) {
        case StateKind::Door:
            if (const auto it = openStates_.find(ref); it != openStates_.end()) return it->second ? 1 : 0;
            break;
        case StateKind::Lock:
            if (const auto it = lockStates_.find(ref); it != lockStates_.end()) return it->second ? 1 : 0;
            break;
        case StateKind::Destruction:
            if (const auto it = destruction_.find(ref); it != destruction_.end()) return it->second;
            break;
        case StateKind::Item:
            if (worldGone_.count(ref)) return 0;
            break;
        default: break;
    }
    return std::nullopt;
}

std::size_t HostSession::answerStateCheck(PlayerId guest, const StateCheck& guestSaid, const std::vector<StateEntry>& ours) {
    Peer* peer = peerByPlayer(guest);
    if (!peer) return 0;  // it left while our game was looking
    std::unordered_map<std::uint64_t, std::uint16_t> game;
    const auto key = [](StateKind k, std::uint32_t ref) { return (static_cast<std::uint64_t>(k) << 32) | ref; };
    for (const auto& e : ours) game[key(e.kind, e.ref)] = e.value;
    auto& referee = referees_[guest];
    StateFix fix;
    const auto flush = [&] {
        if (fix.entries.empty()) return;
        sendTo(*peer, fix);
        fix.entries.clear();
    };
    std::size_t told = 0;
    for (const auto& said : guestSaid.entries) {
        if (!said.ref || !validStateKind(said.kind)) continue;
        // Our own game's word; where it has none (not loaded here), what the session remembers.
        std::optional<std::uint16_t> host;
        if (const auto it = game.find(key(said.kind, said.ref)); it != game.end()) host = it->second;
        const auto kept = rememberedState(said.kind, said.ref);
        if (kept) {
            // An item a player took is gone whatever our game shows of it; a thing is as
            // broken as the furthest any game saw it.
            if (!host || said.kind == StateKind::Item) host = kept;
            else if (said.kind == StateKind::Destruction) host = std::max(*host, *kept);
        }
        // A quest nobody touched this session stands as each player's save has it.
        if ((said.kind == StateKind::QuestStage || said.kind == StateKind::QuestDone) && !questsMoved_.count(said.ref))
            host.reset();
        ++driftStats_.checked;
        const auto verdict = referee.judge(said, host, now_);
        const auto text = [&](std::uint16_t v) {
            const char* name = drift::valueName(said.kind, v);
            return name ? std::string(name) : std::format("at stage {}", v);
        };
        switch (verdict) {
            case drift::Verdict::Unknown: ++driftStats_.unknown; break;
            case drift::Verdict::Settled:
                ++driftStats_.settled;
                log(LogLevel::Info, std::format("host: drift: player {}'s {} {:08X} is {} there now, as here: put right",
                                                static_cast<int>(guest), drift::nameOf(said.kind), said.ref, text(said.value)));
                break;
            case drift::Verdict::Watching: break;
            case drift::Verdict::Fix:
                if (referee.fixesOf(said.kind, said.ref) == 1) ++driftStats_.differed;
                ++driftStats_.fixes;
                ++told;
                log(LogLevel::Info, std::format("host: drift: {} {:08X} is {} in player {}'s game and {} in ours; told to put it "
                                                "right (time {})",
                                                drift::nameOf(said.kind), said.ref, text(said.value), static_cast<int>(guest),
                                                text(*host), referee.fixesOf(said.kind, said.ref)));
                fix.entries.push_back({said.kind, said.ref, *host});
                if (fix.entries.size() >= kMaxStateEntries) flush();
                break;
            case drift::Verdict::Ahead:
                ++driftStats_.ahead;
                log(LogLevel::Info, std::format("host: drift: {} {:08X} is {} in player {}'s game and {} in ours; that way round "
                                                "it can't be put right, left as it is",
                                                drift::nameOf(said.kind), said.ref, text(said.value), static_cast<int>(guest),
                                                text(*host)));
                break;
            case drift::Verdict::GaveUp:
                ++driftStats_.gaveUp;
                log(LogLevel::Warn, std::format("host: drift: {} {:08X} is still {} in player {}'s game and {} in ours after being "
                                                "told {} times; given up",
                                                drift::nameOf(said.kind), said.ref, text(said.value), static_cast<int>(guest),
                                                text(*host), referee.fixesOf(said.kind, said.ref)));
                break;
            default: break;
        }
    }
    flush();
    return told;
}

std::vector<PlayerId> HostSession::votersNow() const {
    std::vector<PlayerId> out{kHostPlayer};
    for (const auto& [conn, p] : peers_)
        if (p.id != kNoPlayer) out.push_back(p.id);
    return out;
}

void HostSession::tellVotes(const std::vector<PartyVote>& steps) {
    for (const auto& v : steps) {
        if (v.step == VoteStep::Open)
            log(LogLevel::Info, std::format("host: party vote {} opened by player {} on quest {:08X} stage {}, {} s",
                                            v.id, static_cast<int>(v.player), v.quest, v.stage, v.seconds));
        else if (v.step == VoteStep::Cast)
            log(LogLevel::Info, std::format("host: party vote {}: player {} says {} ({} yes, {} no)", v.id,
                                            static_cast<int>(v.player), v.value ? "yes" : "no", v.yes, v.no));
        else if (v.step == VoteStep::Closed)
            log(LogLevel::Info, std::format("host: party vote {} on quest {:08X} stage {} closed: {} ({} yes, {} no{})",
                                            v.id, v.quest, v.stage, v.value ? "yes" : "no", v.yes, v.no,
                                            v.tie ? ", the host broke the tie" : ""));
        broadcast(v);
        if (cb_.onVote) cb_.onVote(v);
    }
}

void HostSession::askVote(std::uint32_t quest, std::uint16_t stage) {
    tellVotes(votes_.ask(kHostPlayer, quest, stage, now_, votersNow()));
}

void HostSession::castVote(std::uint32_t id, bool yes) {
    tellVotes(votes_.cast(kHostPlayer, id, yes, now_, votersNow()));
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
    f.player = self_;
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
    const StoryEvent e{self_, kind, a, b, value};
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

void HostSession::noteAlly(const AllyEvent& e) {
    if (e.kind != AllyKind::Follow && e.kind != AllyKind::Standing) return;
    const auto key = std::make_pair(e.actor, static_cast<std::uint8_t>(e.kind));
    // A companion that follows the host again is no news for who joins later.
    if (e.kind == AllyKind::Follow && e.value == 0) {
        allies_.erase(key);
        return;
    }
    if (allies_.size() >= 20000 && !allies_.count(key)) return;
    auto kept = e;
    kept.player = kNoPlayer;
    allies_[key] = kept;
}

void HostSession::sendAllyEvent(AllyEvent e) {
    if (!validAllyEvent(e)) return;
    e.player = kHostPlayer;
    noteAlly(e);
    broadcast(e);
}
void HostSession::sendWorldSwitch(WorldSwitch change) {
    if (!validWorldSwitch(change)) return;
    change.player = self_;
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
    fact.player = self_;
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
    PlayerFx fx{self_, light, std::isfinite(slow) ? std::clamp(slow, kMinSlow, 1.0f) : 1.0f, std::move(chems)};
    fx_[self_] = fx;
    broadcast(fx);
}

void HostSession::sendSuitWear(SuitWear wear) {
    wear.player = kHostPlayer;
    if (wear.pieces.size() > kMaxSuitPieces) wear.pieces.resize(kMaxSuitPieces);
    if (wear.core > 100) wear.core = kNoCore;
    suits_[kHostPlayer] = wear;
    broadcast(wear);
}

bool HostSession::notePaper(const Paper& p) {
    if (p.what == PaperWhat::Read) {
        if (!papersRead_.insert(p.item).second) return false;
    } else {
        const bool newRecord = paperIds_.insert(p.item).second;
        const bool newRef = p.ref && paperRefs_.insert(p.ref).second;
        if (!newRecord && !newRef) return false;
    }
    if (papers_.size() < 8192) papers_.push_back(p);
    return true;
}

bool HostSession::sendPaper(std::uint32_t item, PaperWhat what, bool before, std::uint32_t ref) {
    const Paper p{before ? kNoPlayer : kHostPlayer, item, ref, what};
    if (!validPaper(p) || !notePaper(p)) return false;
    broadcast(p);
    return true;
}

void HostSession::sendPlayerStatus(PlayerStatus status) {
    auto told = tidyStatus(std::move(status), kHostPlayer);
    status_[kHostPlayer] = told;
    broadcast(told);
}

void HostSession::sendCombatFx(CombatFx fx) {
    fx.player = kHostPlayer;
    if (validCombatFx(fx)) broadcast(fx);
}

void HostSession::sendLimbsOff(std::uint32_t actor, std::uint32_t limbs) {
    LimbsOff l{self_, actor, limbs & kLimbBits};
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

void HostSession::setPartyScaling(const PartyScaling& rules) {
    if (rules == partyScaling_) return;
    partyScaling_ = rules;
    broadcast(rules);
}

void HostSession::sendLockState(std::uint32_t ref, bool locked) {
    if (!ref) return;
    const LockState l{self_, ref, locked};
    noteLockState(l);
    broadcast(l);
}

void HostSession::sendOpenState(std::uint32_t ref, bool open) {
    if (!ref) return;
    const OpenState o{self_, ref, open};
    noteOpenState(o);
    broadcast(o);
}

void HostSession::sendTriggerRan(std::uint32_t trigger, std::uint8_t slot, PlayerId who) {
    if (trigger && slot <= 1) broadcast(TriggerEnter{who, trigger, slot});
}

void HostSession::sendContainer(std::uint32_t container, std::uint32_t item, std::int32_t count) {
    if (!container || !item || !count) return;
    const ContainerChange c{self_, container, item, count};
    noteContainer(c);
    broadcast(c);
}

std::size_t HostSession::sendShots(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts) {
    std::size_t count = 0;
    auto packets = shotLedger_.outgoing(shots, impacts, [&](NetId id) { return registry_.isOwner(id, self_); },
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
    std::vector<PlayerInfo> out{{self_, cfg_.playerName}};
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

// ---------------------------------------------------------------------------------------
// A session that outlives its host

std::vector<PlayerInfo> HostSession::away() const {
    std::vector<PlayerInfo> out;
    for (const auto& [id, seat] : seats_) {
        bool here = id == self_;
        for (const auto& [c, p] : peers_) here = here || p.id == id;
        if (!here) out.push_back({id, seat.name});
    }
    return out;
}

void HostSession::pickHeir() {
    // The guest who has been in the session longest and whom the others could reach.
    PlayerId heir = kNoPlayer;
    std::string address;
    if (cfg_.handover && !handedOver_) {
        std::uint32_t best = 0;
        for (const auto& [c, p] : peers_) {
            if (p.id == kNoPlayer || p.reach.empty()) continue;
            const auto seat = seats_.find(p.id);
            if (seat == seats_.end()) continue;
            if (heir == kNoPlayer || seat->second.order < best) {
                heir = p.id;
                address = p.reach;
                best = seat->second.order;
            }
        }
    }
    if (heir == heir_ && address == heirAddress_) return;
    heir_ = heir;
    heirAddress_ = address;
    log(LogLevel::Info, heir == kNoPlayer ? std::string("host: nobody could take the session over if we left")
                                          : std::format("host: if we leave, player {} takes the session over (at '{}')",
                                                        static_cast<int>(heir), address));
    broadcast(Succession{heir_, heirAddress_});
    if (cb_.onHeir) cb_.onHeir(heir_);
    if (heir_ != kNoPlayer) sendBackup(true);
}

void HostSession::sendBackup(bool evenIfSame) {
    lastBackup_ = now_;
    Peer* heir = peerByPlayer(heir_);
    if (!heir) return;
    const auto bytes = exportState();
    std::uint64_t hash = 1469598103934665603ull;
    for (auto b : bytes) hash = (hash ^ b) * 1099511628211ull;
    if (!evenIfSame && hash == backupHash_) return;
    backupHash_ = hash;
    const std::size_t parts = (bytes.size() + kHandoverPartBytes - 1) / kHandoverPartBytes;
    if (!parts || parts > kMaxHandoverParts) {
        log(LogLevel::Warn, std::format("host: what we keep is {} bytes, too much to copy to the heir", bytes.size()));
        return;
    }
    ++backupNo_;
    for (std::size_t i = 0; i < parts; ++i) {
        HandoverState part;
        part.backup = backupNo_;
        part.part = static_cast<std::uint16_t>(i);
        part.parts = static_cast<std::uint16_t>(parts);
        const auto from = bytes.begin() + static_cast<std::ptrdiff_t>(i * kHandoverPartBytes);
        const auto to = bytes.begin() + static_cast<std::ptrdiff_t>(std::min(bytes.size(), (i + 1) * kHandoverPartBytes));
        part.bytes.assign(from, to);
        sendTo(*heir, part);
    }
    log(LogLevel::Debug, std::format("host: copy {} of what we keep sent to player {} ({} bytes in {} parts)", backupNo_,
                                     static_cast<int>(heir_), bytes.size(), parts));
}

PlayerId HostSession::handOver() {
    if (handedOver_) return heir_;
    if (heir_ != kNoPlayer) sendBackup(true);
    handedOver_ = true;
    log(LogLevel::Info, heir_ == kNoPlayer
                            ? std::string("host: we are leaving and nobody can take the session over: it ends")
                            : std::format("host: we are leaving; player {} hosts the session from here on (at '{}')",
                                          static_cast<int>(heir_), heirAddress_));
    broadcast(HostHandover{heir_, heirAddress_});
    return heir_;
}

namespace {
constexpr std::uint32_t kStateMagic = 0x31535057;  // "WPS1"
// Ids the game made while playing (FF000000 on) are one game's own: the old host's mean
// nothing to the game that takes over.
bool ofTheWorld(std::uint32_t ref) { return ref != 0 && ref < 0xFF000000u; }

void putMsg(std::vector<std::uint8_t>& out, std::uint32_t& n, const Message& m) {
    const auto bytes = encode(m);
    if (bytes.size() > 0xFFFF) return;
    out.push_back(static_cast<std::uint8_t>(bytes.size() >> 8));
    out.push_back(static_cast<std::uint8_t>(bytes.size() & 0xFF));
    out.insert(out.end(), bytes.begin(), bytes.end());
    ++n;
}
}  // namespace

std::vector<std::uint8_t> HostSession::exportState() const {
    // First the seats, then what whoever joins later is told, as the very messages a late
    // joiner would get (with who built what kept).
    BitWriter head;
    head.writeU32(kStateMagic);
    head.writeU16(kProtocolVersion);
    head.writeU64(sessionId_);
    head.writeU16(respawns_);
    head.writeU32(seatOrder_);
    // Our own seat is one of them: if we come back as a guest we are the same player.
    std::vector<std::pair<PlayerId, Seat>> seats(seats_.begin(), seats_.end());
    {
        Seat own;
        own.name = cfg_.playerName;
        own.key = ownKey_;
        own.order = 0;
        seats.emplace_back(self_, std::move(own));
    }
    head.writeU8(static_cast<std::uint8_t>(seats.size()));
    for (const auto& [id, seat] : seats) {
        bool here = id == self_;
        for (const auto& [c, p] : peers_) here = here || p.id == id;
        head.writeU8(id);
        head.writeString(seat.name);
        head.writeU64(seat.key);
        head.writeU32(seat.order);
        // Whoever is here now has been told everything up to now.
        head.writeU32(static_cast<std::uint32_t>(here ? collected_.size() : seat.collectedTold));
        head.writeU32(static_cast<std::uint32_t>(here ? quests_.size() : seat.questsTold));
        head.writeU32(here ? 0u : static_cast<std::uint32_t>(seat.containers.size()));
        if (!here)
            for (const auto& [key, count] : seat.containers) {
                head.writeU32(key.first);
                head.writeU32(key.second);
                head.writeU32(static_cast<std::uint32_t>(count));
            }
        head.writeU16(here ? std::uint16_t{0} : static_cast<std::uint16_t>(seat.rewards.size()));
        if (!here)
            for (const auto& r : seat.rewards) {
                head.writeU8(r.player);
                head.writeU32(r.item);
                head.writeU32(r.count);
                head.writeU32(r.quest);
            }
    }
    head.writeU32(static_cast<std::uint32_t>(openDoors_.size()));
    for (auto ref : openDoors_) head.writeU32(ref);
    head.writeU32(static_cast<std::uint32_t>(takenItems_.size()));
    for (auto ref : takenItems_) head.writeU32(ref);

    std::vector<std::uint8_t> body;
    std::uint32_t n = 0;
    for (const auto& [key, count] : containers_)
        if (count != 0) putMsg(body, n, ContainerChange{kNoPlayer, key.first, key.second, count});
    for (const auto& got : collected_) putMsg(body, n, got);
    for (const auto& q : quests_) putMsg(body, n, q);
    for (const auto& [key, f] : factionStates_) putMsg(body, n, f);
    for (const auto& [form, value] : worldValues_) putMsg(body, n, StoryEvent{kNoPlayer, StoryKind::WorldValue, form, 0, value});
    for (const auto& [ref, locked] : lockStates_) putMsg(body, n, LockState{kNoPlayer, ref, locked});
    for (const auto& [ref, open] : openStates_) putMsg(body, n, OpenState{kNoPlayer, ref, open});
    for (const auto& [key, sw] : switches_) putMsg(body, n, sw);
    for (const auto& [ref, stage] : destruction_) putMsg(body, n, Destruction{kNoPlayer, ref, stage});
    for (const auto& [ref, owner] : worldGone_) putMsg(body, n, ObjectGone{owner, ref});
    for (const auto& [key, c] : built_) putMsg(body, n, c);
    for (const auto ref : scrapped_) {
        WorkshopChange c;
        c.what = BuildChange::Removed;
        c.ref = ref;
        putMsg(body, n, c);
    }
    for (const auto workshop : workshopsTold_) {
        WorkshopChange c;
        c.what = BuildChange::AllTold;
        c.workshop = workshop;
        putMsg(body, n, c);
    }
    for (const auto& [key, f] : facts_) putMsg(body, n, f);
    for (const auto& [actor, limbs] : limbsOff_)
        if (ofTheWorld(actor)) putMsg(body, n, LimbsOff{kNoPlayer, actor, limbs});
    for (const auto& [actor, spell] : mutated_)
        if (ofTheWorld(actor)) putMsg(body, n, Mutation{actor, spell});
    {
        MapMarkers all{kNoPlayer, {}};
        for (const auto& [ref, flags] : markers_) {
            all.markers.push_back({ref, flags});
            if (all.markers.size() == kMaxMarkersPerMessage) {
                putMsg(body, n, all);
                all.markers.clear();
            }
        }
        if (!all.markers.empty()) putMsg(body, n, all);
    }

    std::vector<std::uint8_t> out = head.finish();
    const std::uint32_t headBytes = static_cast<std::uint32_t>(out.size());
    // [u32 bytes of head][head][u32 messages][messages]
    std::vector<std::uint8_t> all;
    auto put32 = [&all](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) all.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    put32(headBytes);
    all.insert(all.end(), out.begin(), out.end());
    put32(n);
    all.insert(all.end(), body.begin(), body.end());
    return all;
}

bool HostSession::importState(const std::vector<std::uint8_t>& bytes) {
    auto get32 = [&bytes](std::size_t at) {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(bytes[at + i]) << (8 * i);
        return v;
    };
    if (bytes.size() < 8) return false;
    const std::size_t headBytes = get32(0);
    if (headBytes > bytes.size() - 8) return false;
    BitReader head(std::span<const std::uint8_t>(bytes.data() + 4, headBytes));
    if (head.readU32() != kStateMagic || head.readU16() != kProtocolVersion) return false;
    const auto session = head.readU64();
    const auto respawns = head.readU16();
    const auto seatOrder = head.readU32();
    std::map<PlayerId, Seat> seats;
    const int seatCount = head.readU8();
    if (seatCount > kMaxPlayers) return false;
    for (int i = 0; i < seatCount && !head.overflowed(); ++i) {
        const PlayerId id = head.readU8();
        Seat seat;
        seat.name = head.readString();
        seat.key = head.readU64();
        seat.order = head.readU32();
        seat.collectedTold = head.readU32();
        seat.questsTold = head.readU32();
        const auto boxes = head.readU32();
        if (boxes > 20000) return false;
        for (std::uint32_t k = 0; k < boxes && !head.overflowed(); ++k) {
            const auto container = head.readU32();
            const auto item = head.readU32();
            const auto count = static_cast<std::int32_t>(head.readU32());
            if (ofTheWorld(container)) seat.containers[{container, item}] = count;
        }
        const auto rewards = head.readU16();
        if (rewards > 500) return false;
        for (std::uint16_t k = 0; k < rewards && !head.overflowed(); ++k) {
            QuestReward r;
            r.player = head.readU8();
            r.item = head.readU32();
            r.count = head.readU32();
            r.quest = head.readU32();
            seat.rewards.push_back(r);
        }
        if (id >= kMaxPlayers) return false;
        // Everyone is away until they show up at our door.
        seat.leftAt = 0;
        if (id != self_) seats[id] = std::move(seat);
    }
    std::unordered_set<std::uint32_t> openDoors, takenItems;
    for (auto count = head.readU32(); count > 0 && !head.overflowed(); --count) openDoors.insert(head.readU32());
    for (auto count = head.readU32(); count > 0 && !head.overflowed(); --count) takenItems.insert(head.readU32());
    if (head.overflowed()) return false;

    std::size_t at = 4 + headBytes;
    const std::uint32_t n = get32(at);
    at += 4;
    std::vector<Message> msgs;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (at + 2 > bytes.size()) return false;
        const std::size_t len = static_cast<std::size_t>(bytes[at]) << 8 | bytes[at + 1];
        at += 2;
        if (at + len > bytes.size()) return false;
        auto msg = decode(std::vector<std::uint8_t>(bytes.begin() + static_cast<std::ptrdiff_t>(at),
                                                    bytes.begin() + static_cast<std::ptrdiff_t>(at + len)));
        at += len;
        if (!msg) return false;
        msgs.push_back(std::move(*msg));
    }

    // All of it reads: take it.
    (void)session;
    respawns_ = respawns;
    seatOrder_ = seatOrder;
    seats_ = std::move(seats);
    openDoors_ = std::move(openDoors);
    takenItems_ = std::move(takenItems);
    for (auto& m : msgs) {
        if (auto* box = std::get_if<ContainerChange>(&m)) {
            if (ofTheWorld(box->container)) containers_[{box->container, box->item}] = box->count;
        } else if (auto* got = std::get_if<Collected>(&m)) {
            collectedIds_.insert(got->item);
            if (got->ref) collectedRefs_.insert(got->ref);
            collected_.push_back(*got);
        } else if (auto* q = std::get_if<QuestProgress>(&m)) {
            q->late = false;
            quests_.push_back(*q);
        } else if (auto* f = std::get_if<FactionState>(&m)) {
            factionStates_[{f->faction, f->other}] = *f;
        } else if (auto* e = std::get_if<StoryEvent>(&m)) {
            if (e->kind == StoryKind::WorldValue) worldValues_[e->a] = e->value;
        } else if (auto* l = std::get_if<LockState>(&m)) {
            if (ofTheWorld(l->ref)) lockStates_[l->ref] = l->locked;
        } else if (auto* o = std::get_if<OpenState>(&m)) {
            if (ofTheWorld(o->ref)) openStates_[o->ref] = o->open;
        } else if (auto* sw = std::get_if<WorldSwitch>(&m)) {
            if (ofTheWorld(sw->ref) && switchSlot(sw->kind)) switches_[{sw->ref, switchSlot(sw->kind)}] = *sw;
        } else if (auto* d = std::get_if<Destruction>(&m)) {
            if (ofTheWorld(d->ref)) destruction_[d->ref] = d->stage;
        } else if (auto* g = std::get_if<ObjectGone>(&m)) {
            if (ofTheWorld(g->ref)) worldGone_[g->ref] = g->owner;
        } else if (auto* c = std::get_if<WorkshopChange>(&m)) {
            if (c->what == BuildChange::AllTold) workshopsTold_.insert(c->workshop);
            else if (c->what == BuildChange::Removed) scrapped_.insert(c->ref);
            else built_[builtKey(c->maker, c->ref)] = *c;
        } else if (auto* fact = std::get_if<SettlementFact>(&m)) {
            noteFact(*fact);
        } else if (auto* limbs = std::get_if<LimbsOff>(&m)) {
            limbsOff_[limbs->actor] = limbs->limbs & kLimbBits;
        } else if (auto* mut = std::get_if<Mutation>(&m)) {
            mutated_[mut->actor] = mut->spell;
        } else if (auto* places = std::get_if<MapMarkers>(&m)) {
            for (const auto& k : places->markers) markers_[k.ref] = k.flags;
        }
    }
    return true;
}

void HostSession::adopt(const Takeover& from) {
    self_ = from.self;
    sessionId_ = from.session;
    cfg_.difficulty = from.difficulty;
    const bool read = !from.state.empty() && importState(from.state);
    // The old host's own seat is in its copy; ours is not a guest's any more.
    seats_.erase(self_);
    for (auto& [id, seat] : seats_) seatOrder_ = std::max(seatOrder_, seat.order);
    log(read ? LogLevel::Info : LogLevel::Warn,
        std::format("host: taking over session {:016X} as player {} ({}): {}", sessionId_, static_cast<int>(self_),
                    from.goodbye ? "the old host handed it over" : "the old host vanished",
                    read ? std::format("{} seats, {} containers changed, {} collectibles, {} quest changes, {} things built "
                                       "taken from the old host's last copy",
                                       seats_.size(), containers_.size(), collected_.size(), quests_.size(), built_.size())
                         : from.state.empty() ? std::string("no copy of what the old host kept; starting its records anew")
                                              : std::string("the old host's copy could not be read; starting its records anew")));
    if (from.area) area_[self_] = from.area;
    if (from.down) down_.insert(self_);
    if (from.fx) {
        auto fx = *from.fx;
        fx.player = self_;
        fx_[self_] = fx;
    }
    adoptedLook_ = from.look;
    adoptedGear_ = from.gear;
}

HostSession::Peer* HostSession::peerByPlayer(PlayerId id) {
    for (auto& [c, p] : peers_)
        if (p.id == id) return &p;
    return nullptr;
}

}  // namespace wp
