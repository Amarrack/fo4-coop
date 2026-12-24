#include <algorithm>
#include <cmath>
#include <format>

#include "wp/session.h"

namespace wp {

ClientSession::ClientSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb)
    : transport_(transport), cfg_(std::move(cfg)), cb_(std::move(cb)) {}

bool ClientSession::join(const std::string& address) {
    conn_ = transport_.connect(address);
    if (!conn_) {
        log(LogLevel::Error, std::format("guest: could not start connecting to '{}'", address));
        return false;
    }
    state_ = State::Connecting;
    failure_.clear();
    connectAsked_ = false;
    address_ = address;
    left_ = false;
    if (!session_ && cfg_.rejoinSession && cfg_.rejoinKey) {
        // Our seat in the session we were in last: if this host runs that session, we are
        // the same player again.
        session_ = cfg_.rejoinSession;
        key_ = cfg_.rejoinKey;
    }
    log(LogLevel::Info, std::format("guest: connecting to '{}' (connection {}) as '{}', protocol {}, game {}, mod {}, "
                                    "load order {:016X}",
                                    address, conn_, cfg_.playerName, kProtocolVersion, cfg_.gameVersion,
                                    cfg_.modVersion, cfg_.loadOrderHash));
    return true;
}

void ClientSession::leave() {
    const auto& st = meter_.stats();
    log(LogLevel::Info, std::format("guest: leaving; link was rtt avg {:.0f} ms (min {:.0f}, max {:.0f}), loss {:.0f}%, "
                                    "{} packets in / {} out",
                                    st.rttAvgMs, st.rttMinMs, st.rttMaxMs, st.lossPercent, st.packetsIn,
                                    st.packetsOut));
    if (conn_) transport_.disconnect(conn_);
    conn_ = 0;
    left_ = true;
    state_ = State::Disconnected;
}

void ClientSession::sendHello() {
    Hello h;
    h.gameVersion = cfg_.gameVersion;
    h.modVersion = cfg_.modVersion;
    h.loadOrderHash = cfg_.loadOrderHash;
    h.name = cfg_.playerName;
    h.session = session_;
    h.key = key_;
    h.was = !session_ ? kNoPlayer : id_ != kNoPlayer ? id_ : cfg_.rejoinWas;
    // Our game went on running since the host last heard us: only tell us what we missed.
    h.resume = state_ == State::Reconnecting;
    h.listenPort = cfg_.listenPort;
    h.dlc = dlcMask(cfg_.loadOrder);
    send(h);
}

void ClientSession::forgetOthers() {
    // The host's actors go back to our own game, the other players' stand-ins go: whoever
    // is host when we are back in tells us about all of them again.
    for (const auto& e : registry_.list(EntityKind::Npc))
        if (cb_.onNpcGone) cb_.onNpcGone(e.id);
    std::vector<PlayerId> others;
    for (const auto& [id, name] : players_)
        if (id != id_) others.push_back(id);
    for (PlayerId id : others) {
        players_.erase(id);
        if (cb_.onPlayerLeft) cb_.onPlayerLeft(id);
    }
    registry_.clear();
    remote_.clear();
    appearance_.clear();
    equipment_.clear();
    sentPast_.clear();
}

void ClientSession::endSession(const std::string& why) {
    if (conn_) transport_.disconnect(conn_);
    conn_ = 0;
    failure_ = why;
    state_ = State::Disconnected;
    log(LogLevel::Warn, std::format("guest: the session is over for us: {}", why));
}

void ClientSession::lostHost(const std::string& why) {
    if (conn_) transport_.disconnect(conn_);
    conn_ = 0;
    const bool named = cfg_.handover && heir_ == id_ && id_ != kNoPlayer;
    if (goodbye_ && named) {
        // The host left and handed the session to us.
        forgetOthers();
        state_ = State::TakingOver;
        log(LogLevel::Info, std::format("guest: {}; the session is ours to host now (the last copy of what the host "
                                        "kept is {} bytes)", why, backup_.size()));
        return;
    }
    if (cfg_.rejoinFor == 0 || !session_) {
        forgetOthers();
        state_ = State::Disconnected;
        failure_ = "the connection to the host was lost";
        log(LogLevel::Warn, std::format("guest: {}; not trying to get back in", why));
        return;
    }
    log(LogLevel::Warn, std::format("guest: {}; trying to get back in for {:.0f} s{}", why,
                                    static_cast<double>(cfg_.rejoinFor) / kTickRate,
                                    !moveTo_.empty() ? " at " + moveTo_
                                    : named          ? " (we take the session over if the host stays away)"
                                                     : ""));
    forgetOthers();
    state_ = State::Reconnecting;
    lostAt_ = now_;
    nextTry_ = now_;       // the first try at once
    tries_ = 0;
    tryHeir_ = false;
    if (cb_.onLink) cb_.onLink(true, false);
}

void ClientSession::tryAgain() {
    // Where to: the address the host sent us to; else the host we had, and once it has
    // been away long enough for its heir to have taken over, the heir's address in turns.
    const bool heirIsUp = moveTo_.empty() && heir_ != kNoPlayer && heir_ != id_ && !heirAddress_.empty() &&
                          now_ - lostAt_ >= cfg_.takeoverAfter;
    tryAddress_ = !moveTo_.empty() ? moveTo_ : (heirIsUp && tryHeir_) ? heirAddress_ : address_;
    tryHeir_ = !tryHeir_;
    ++tries_;
    conn_ = transport_.connect(tryAddress_);
    tryAt_ = now_;
    nextTry_ = now_ + cfg_.rejoinEvery;
    log(LogLevel::Info, std::format("guest: try {} to get back in, at '{}'{}", tries_, tryAddress_,
                                    conn_ ? "" : ": could not start connecting"));
}

Takeover ClientSession::takeover() const {
    Takeover t;
    t.session = session_;
    t.self = id_;
    t.oldHost = hostId_;
    t.difficulty = hostDifficulty_;
    t.goodbye = goodbye_;
    t.state = backup_;
    // The old host's copy names records by the old host's numbers. With another load order
    // here (plugins numbered differently, see load_order.h) those would be the wrong records
    // in our game, so the copy is left out and the records start anew.
    if (!toLocal_.identity() && !t.state.empty()) {
        log(LogLevel::Warn, std::format("guest: the old host's copy of its records ({} bytes) uses its own plugin numbers, "
                                        "which differ from ours; not taken over",
                                        t.state.size()));
        t.state.clear();
    }
    t.area = ownArea_.value_or(0);
    t.down = ownDown_;
    t.fx = ownFx_;
    t.look = ownLook_;
    t.gear = ownGear_;
    return t;
}

void ClientSession::update(Tick now) {
    now_ = now;
    if (state_ == State::InSession && cfg_.rejoinFor && now_ - lastHeard_ > cfg_.timeoutAfter)
        lostHost(std::format("nothing heard from the host for {:.0f} s",
                             static_cast<double>(now_ - lastHeard_) / kTickRate));
    if (state_ == State::Reconnecting) {
        const bool named = cfg_.handover && heir_ == id_ && moveTo_.empty();
        if (named && now_ - lostAt_ >= cfg_.takeoverAfter) {
            // The host has been away long enough: the session goes on with us as host.
            if (conn_) transport_.disconnect(conn_);
            conn_ = 0;
            state_ = State::TakingOver;
            log(LogLevel::Warn, std::format("guest: the host has been away for {:.0f} s; the session is ours to host "
                                            "now (the last copy of what the host kept is {} bytes)",
                                            static_cast<double>(now_ - lostAt_) / kTickRate, backup_.size()));
        } else if (now_ - lostAt_ > cfg_.rejoinFor) {
            endSession("the connection to the host was lost and could not be made again");
        } else if (conn_ && now_ - tryAt_ > cfg_.rejoinAttempt) {
            log(LogLevel::Info, std::format("guest: no answer from '{}'", tryAddress_));
            transport_.disconnect(conn_);
            conn_ = 0;
        } else if (!conn_ && now_ >= nextTry_) {
            tryAgain();
        }
    }
    // The host has to answer our Hello with a welcome or a rejection. Silence (a host
    // that is gone, or one whose rejection got lost) must not look like "connecting" forever.
    if (state_ == State::Connecting) {
        if (!connectAsked_) {
            connectAsked_ = true;
            connectAt_ = now;
        } else if (now - connectAt_ > cfg_.connectTimeout) {
            failure_ = "the host did not answer";
            log(LogLevel::Warn, std::format("guest: no answer from the host {:.0f} s after connecting; giving up",
                                            static_cast<double>(cfg_.connectTimeout) / kTickRate));
            if (conn_) transport_.disconnect(conn_);
            state_ = State::Disconnected;
        }
    }
    if (state_ == State::InSession)
        for (const auto& copy : events_.due()) send(copy);
    TransportEvent ev;
    while (transport_.poll(ev)) {
        if (ev.conn != conn_) continue;
        switch (ev.type) {
            case TransportEvent::Type::Connected: {
                log(LogLevel::Info, "guest: connected; sending Hello");
                sendHello();
                break;
            }
            case TransportEvent::Type::Disconnected:
                if (state_ == State::InSession) {
                    lostHost(goodbye_ ? "the host left" : "the connection to the host closed");
                    break;
                }
                if (state_ == State::Reconnecting) {
                    log(LogLevel::Info, std::format("guest: '{}' could not be reached", tryAddress_));
                    conn_ = 0;
                    break;
                }
                log(state_ == State::Rejected ? LogLevel::Info : LogLevel::Warn,
                    std::format("guest: connection to the host closed ({})",
                                state_ == State::Connecting   ? "while connecting: host unreachable or refused"
                                : state_ == State::Rejected   ? "after a rejection"
                                : state_ == State::InSession  ? "during the session"
                                                              : "after leaving"));
                if (state_ == State::Connecting) failure_ = "the host could not be reached, or closed the connection";
                if (state_ != State::Rejected) state_ = State::Disconnected;
                break;
            case TransportEvent::Type::Data: onData(ev.data); break;
        }
    }
    if (state_ == State::InSession && now_ - lastHeartbeat_ >= cfg_.heartbeatEvery) {
        lastHeartbeat_ = now_;
        send(Heartbeat{now_});
    }
    if (state_ == State::InSession) {
        const auto ms = nowMs();
        meter_.expire(ms);
        if (auto ping = meter_.due(ms, cfg_.pingEveryMs)) send(*ping);
    }
}

void ClientSession::onData(const std::vector<std::uint8_t>& bytes) {
    lastHeard_ = now_;
    meter_.countIn(bytes);
    if (cb_.onPacket)
        cb_.onPacket(PacketTrace{false, hostId_, bytes.empty() ? std::uint8_t{0} : bytes[0], bytes.size(),
                                 Channel::Reliable});
    auto msg = decode(bytes);
    if (!msg) {
        log(LogLevel::Warn, std::format("guest: unreadable packet from the host: {} bytes, {}", bytes.size(),
                                        bytes.empty() ? std::string("empty") : msgTypeName(bytes[0])));
        return;
    }
    if (auto* ping = std::get_if<Ping>(&*msg)) {
        send(Pong{ping->seq, ping->sentMs});
        return;
    }
    if (auto* pong = std::get_if<Pong>(&*msg)) {
        meter_.onPong(*pong, nowMs());
        return;
    }

    if (!mapForms(*msg, toLocal_)) {
        // About a record of a plugin our game doesn't have (a DLC the host owns and we don't).
        if (++lostIn_ <= 20 || lostIn_ % 500 == 0)
            log(LogLevel::Info, std::format("guest: {} from the host is about something our game doesn't have (a plugin "
                                            "we lack); left out ({} so far)",
                                            msgTypeName(bytes[0]), lostIn_));
        return;
    }

    if (auto* w = std::get_if<Welcome>(&*msg)) {
        const bool back = state_ == State::Reconnecting;
        const bool moved = back && w->hostId != hostId_;
        const PlayerId was = id_;
        hostDlc_ = w->dlc;
        {
            LoadOrder hosts;
            hosts.plugins = w->plugins;
            toLocal_ = FormMap::between(hosts, cfg_.loadOrder);
            toHost_ = FormMap::between(cfg_.loadOrder, hosts);
            auto names = [](const std::vector<std::string>& v) {
                std::string out;
                for (std::size_t i = 0; i < v.size() && i < 40; ++i) out += (i ? ", " : "") + v[i];
                if (v.size() > 40) out += std::format(" and {} more", v.size() - 40);
                return out.empty() ? std::string("none") : out;
            };
            log(LogLevel::Info, std::format("guest: load orders: host {} plugins (DLC: {}), ours {} (DLC: {}); {}",
                                            hosts.plugins.size(), dlcList(hostDlc_), cfg_.loadOrder.plugins.size(),
                                            dlcList(dlcMask(cfg_.loadOrder)),
                                            hosts.plugins.empty() || cfg_.loadOrder.plugins.empty()
                                                ? "a list is empty, record ids are used as they come"
                                                : toLocal_.identity() && toHost_.identity()
                                                      ? "the same plugins with the same numbers, record ids need no matching"
                                                      : std::format("{} plugins have another number here and are matched by name; "
                                                                    "the host has and we lack: {}; we have and the host lacks: {}",
                                                                    toLocal_.renumbered(), names(toLocal_.missing()),
                                                                    names(toHost_.missing()))));
        }
        state_ = State::InSession;
        players_.clear();
        id_ = w->yourId;
        avatar_ = w->yourAvatar;
        hostDifficulty_ = w->difficulty;
        hostId_ = w->hostId;
        session_ = w->session;
        key_ = w->key;
        ++welcomes_;
        meter_ = LinkMeter{hostId_};
        if (back) {
            // The host we are with now names its own heir; what the old one said is void.
            address_ = tryAddress_;
            moveTo_.clear();
            heir_ = kNoPlayer;
            heirAddress_.clear();
            goodbye_ = false;
            backup_.clear();
            backupParts_.clear();
            backupHave_ = 0;
        }
        registry_.insert({avatar_, EntityKind::PlayerAvatar, id_, 0});
        players_[id_] = cfg_.playerName;
        for (const auto& p : w->players) players_[p.id] = p.name;
        log(LogLevel::Info, std::format("guest: welcomed as player {}, avatar {}, host tick {}, host difficulty {}, "
                                        "{} players in the session, host is player {}, session {:016X}{}",
                                        static_cast<int>(id_), avatar_, w->hostTick, static_cast<int>(hostDifficulty_),
                                        players_.size(), static_cast<int>(hostId_), session_,
                                        !back        ? ""
                                        : w->resumed ? "; back in our seat, told what we missed"
                                                     : "; back in, told everything again"));
        if (back) {
            if (was != id_)
                log(LogLevel::Warn, std::format("guest: we were player {} and are player {} now", static_cast<int>(was),
                                                static_cast<int>(id_)));
            // The host forgot what our character looks like and where it is when we dropped out.
            if (ownLook_) {
                ownLook_->avatar = avatar_;
                send(*ownLook_);
            }
            if (ownGear_) {
                ownGear_->avatar = avatar_;
                send(*ownGear_);
            }
            if (ownArea_) send(PlayerArea{id_, *ownArea_});
            if (ownDown_) send(PlayerLife{id_, true});
            if (ownFx_) {
                ownFx_->player = id_;
                send(*ownFx_);
            }
            if (cb_.onLink) cb_.onLink(false, moved);
        }
    } else if (auto* next = std::get_if<Succession>(&*msg)) {
        heir_ = next->heir;
        heirAddress_ = next->address;
        log(LogLevel::Info, heir_ == kNoPlayer
                                ? std::string("guest: nobody takes the session over if the host leaves")
                                : std::format("guest: if the host leaves, player {}{} takes the session over (at '{}')",
                                              static_cast<int>(heir_), heir_ == id_ ? " (us)" : "", heirAddress_));
    } else if (auto* part = std::get_if<HandoverState>(&*msg)) {
        if (part->backup != backupNo_ || backupParts_.size() != part->parts) {
            backupNo_ = part->backup;
            backupParts_.assign(part->parts, {});
            backupHave_ = 0;
        }
        if (backupParts_[part->part].empty() && !part->bytes.empty()) {
            backupParts_[part->part] = std::move(part->bytes);
            if (++backupHave_ == backupParts_.size()) {
                backup_.clear();
                for (const auto& p : backupParts_) backup_.insert(backup_.end(), p.begin(), p.end());
                backupParts_.clear();
                backupHave_ = 0;
                log(LogLevel::Debug, std::format("guest: copy {} of what the host keeps is here ({} bytes)", backupNo_,
                                                 backup_.size()));
            }
        }
    } else if (auto* bye = std::get_if<HostHandover>(&*msg)) {
        goodbye_ = true;
        if (bye->heir == kNoPlayer || !cfg_.handover) {
            forgetOthers();
            endSession("the host left and nobody could take the session over");
        } else if (bye->heir == id_) {
            heir_ = id_;
            lostHost("the host left and handed the session to us");
        } else {
            heir_ = bye->heir;
            heirAddress_ = bye->address;
            moveTo_ = bye->address;
            lostHost(std::format("the host left; player {} hosts the session now", static_cast<int>(bye->heir)));
            // The new host needs a moment to start listening.
            nextTry_ = now_ + cfg_.rejoinEvery;
        }
    } else if (auto* r = std::get_if<Reject>(&*msg)) {
        if (state_ == State::Reconnecting && moveTo_.empty() && now_ - lostAt_ <= cfg_.rejoinFor &&
            r->reason == RejectReason::SessionFull) {
            // Our old connection may not have been dropped yet on the host's side: try again.
            log(LogLevel::Info, "guest: the host has no free seat yet; trying again");
            transport_.disconnect(conn_);
            conn_ = 0;
            return;
        }
        if (conn_) transport_.disconnect(conn_);
        conn_ = 0;
        state_ = State::Rejected;
        log(LogLevel::Warn, std::format("guest: the host rejected us: {}{}{}", toString(r->reason),
                                        r->detail.empty() ? "" : ": ", r->detail));
        if (cb_.onRejected) cb_.onRejected(*r);
    } else if (auto* j = std::get_if<PlayerJoined>(&*msg)) {
        players_[j->player.id] = j->player.name;
        log(LogLevel::Info, std::format("guest: '{}' is player {}, avatar {}", j->player.name,
                                        static_cast<int>(j->player.id), j->avatar));
        registry_.insert({j->avatar, EntityKind::PlayerAvatar, j->player.id, 0});
        if (cb_.onPlayerJoined) cb_.onPlayerJoined(j->player, j->avatar);
    } else if (auto* l = std::get_if<PlayerLeft>(&*msg)) {
        log(LogLevel::Info, std::format("guest: player {} left", static_cast<int>(l->id)));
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
        if (!registry_.find(s->state.id)) registry_.insert({s->state.id, EntityKind::Npc, hostId_, 0});
        if (remote_[s->state.id].push(s->state, now_) && cb_.onActorState) cb_.onActorState(s->state);
    } else if (auto* batch = std::get_if<SnapshotBatch>(&*msg)) {
        for (const auto& st : batch->states) {
            if (registry_.isOwner(st.id, id_)) continue;  // we are the authority; ignore echoes
            if (!registry_.find(st.id)) registry_.insert({st.id, EntityKind::Npc, hostId_, 0});
            if (remote_[st.id].push(st, now_) && cb_.onActorState) cb_.onActorState(st);
        }
    } else if (auto* moves = std::get_if<ObjectMoves>(&*msg)) {
        if (cb_.onObjects) cb_.onObjects(moves->objects, false);
    } else if (auto* rest = std::get_if<ObjectRest>(&*msg)) {
        if (cb_.onObjects) cb_.onObjects(rest->objects, true);
    } else if (auto* gone = std::get_if<ObjectGone>(&*msg)) {
        if (cb_.onObjectGone) cb_.onObjectGone(*gone);
    } else if (auto* holds = std::get_if<ContainerContents>(&*msg)) {
        if (cb_.onContents) cb_.onContents(*holds);
    } else if (auto* got = std::get_if<Collected>(&*msg)) {
        if (got->player != id_ && got->item && cb_.onCollected) cb_.onCollected(*got);
    } else if (auto* gear = std::get_if<NpcGear>(&*msg)) {
        if (gear->npc != kInvalidNetId && cb_.onNpcGear) cb_.onNpcGear(*gear);
    } else if (auto* mark = std::get_if<CampaignMark>(&*msg)) {
        if (mark->campaign && cb_.onCampaign) cb_.onCampaign(*mark);
    } else if (auto* enc = std::get_if<Encounter>(&*msg)) {
        if (enc->quest && cb_.onEncounter) cb_.onEncounter(*enc);
    } else if (auto* radio = std::get_if<RadioLine>(&*msg)) {
        if (radio->scene && radio->topic && cb_.onRadio) cb_.onRadio(*radio);
    } else if (auto* kill = std::get_if<KillXp>(&*msg)) {
        if (kill->player != id_ && kill->actor && kill->xp && kill->xp <= kMaxKillXp && cb_.onKillXp) cb_.onKillXp(*kill);
    } else if (auto* reward = std::get_if<QuestReward>(&*msg)) {
        if (reward->player != id_ && validQuestReward(*reward) && cb_.onQuestReward) cb_.onQuestReward(*reward);
    } else if (auto* quest = std::get_if<QuestProgress>(&*msg)) {
        if (quest->player != id_ && quest->quest && cb_.onQuest) cb_.onQuest(*quest);
    } else if (auto* door = std::get_if<OpenState>(&*msg)) {
        if (door->player != id_ && cb_.onOpenState) cb_.onOpenState(*door);
    } else if (auto* fix = std::get_if<StateFix>(&*msg)) {
        if (!fix->entries.empty()) {
            log(LogLevel::Debug, std::format("guest: the host says {} things stand differently in its game; ours are put right",
                                             fix->entries.size()));
            if (cb_.onStateFix) cb_.onStateFix(*fix);
        }
    } else if (auto* scale = std::get_if<PartyScaling>(&*msg)) {
        if (cb_.onPartyScaling) cb_.onPartyScaling(*scale);
    } else if (auto* vote = std::get_if<PartyVote>(&*msg)) {
        if (vote->step != VoteStep::Ask && cb_.onVote) cb_.onVote(*vote);
    } else if (auto* lock = std::get_if<LockState>(&*msg)) {
        if (lock->player != id_ && lock->ref && cb_.onLockState) cb_.onLockState(*lock);
    } else if (auto* fac = std::get_if<FactionState>(&*msg)) {
        if (fac->player != id_ && fac->faction && fac->reaction <= 3 && cb_.onFactionState) cb_.onFactionState(*fac);
    } else if (auto* story = std::get_if<StoryEvent>(&*msg)) {
        if (story->player != id_ && cb_.onStory) cb_.onStory(*story);
    } else if (auto* ally = std::get_if<AllyEvent>(&*msg)) {
        if (ally->player != id_ && validAllyEvent(*ally) && cb_.onAllyEvent) cb_.onAllyEvent(*ally);
    } else if (auto* sw = std::get_if<WorldSwitch>(&*msg)) {
        if (sw->player != id_ && validWorldSwitch(*sw) && cb_.onWorldSwitch) cb_.onWorldSwitch(*sw);
    } else if (auto* fact = std::get_if<SettlementFact>(&*msg)) {
        if (fact->player != id_ && fact->subject.ref && cb_.onFact) cb_.onFact(*fact);
    } else if (auto* fx = std::get_if<PlayerFx>(&*msg)) {
        if (fx->player != id_ && fx->player != kNoPlayer && cb_.onPlayerFx) {
            fx->slow = std::isfinite(fx->slow) ? std::clamp(fx->slow, kMinSlow, 1.0f) : 1.0f;
            cb_.onPlayerFx(*fx);
        }
    } else if (auto* wear = std::get_if<SuitWear>(&*msg)) {
        if (wear->player != id_ && wear->player != kNoPlayer && cb_.onSuitWear) {
            if (wear->core > 100) wear->core = kNoCore;
            cb_.onSuitWear(*wear);
        }
    } else if (auto* paper = std::get_if<Paper>(&*msg)) {
        if (paper->player != id_ && validPaper(*paper) && cb_.onPaper) cb_.onPaper(*paper);
    } else if (auto* status = std::get_if<PlayerStatus>(&*msg)) {
        const PlayerId whose = status->player;
        if (whose != id_ && whose != kNoPlayer && cb_.onPlayerStatus) cb_.onPlayerStatus(tidyStatus(std::move(*status), whose));
    } else if (auto* combat = std::get_if<CombatFx>(&*msg)) {
        if (combat->player != id_ && combat->player != kNoPlayer && validCombatFx(*combat) && cb_.onCombatFx) cb_.onCombatFx(*combat);
    } else if (auto* limbs = std::get_if<LimbsOff>(&*msg)) {
        limbs->limbs &= kLimbBits;
        if (limbs->player != id_ && limbs->actor && limbs->limbs && cb_.onLimbsOff) cb_.onLimbsOff(*limbs);
    } else if (auto* zones = std::get_if<ZoneStates>(&*msg)) {
        if (cb_.onZones) cb_.onZones(*zones);
    } else if (auto* cleared = std::get_if<PlaceStates>(&*msg)) {
        if (!cleared->places.empty() && cb_.onPlaces) cb_.onPlaces(*cleared);
    } else if (auto* loot = std::get_if<NpcLoot>(&*msg)) {
        if (loot->actor && cb_.onNpcLoot) cb_.onNpcLoot(*loot);
    } else if (auto* fate = std::get_if<ActorFate>(&*msg)) {
        if (fate->actor && fate->player != id_ && cb_.onFate) cb_.onFate(*fate);
    } else if (auto* st = std::get_if<Stewards>(&*msg)) {
        stewards_ = st->who;
        if (cb_.onStewards) cb_.onStewards(*st);
    } else if (auto* mut = std::get_if<Mutation>(&*msg)) {
        if (mut->actor && cb_.onMutation) cb_.onMutation(*mut);
    } else if (auto* skip = std::get_if<TimeSkip>(&*msg)) {
        if (cb_.onTimeSkip) cb_.onTimeSkip(*skip);
    } else if (auto* places = std::get_if<MapMarkers>(&*msg)) {
        if (places->player != id_ && !places->markers.empty() && cb_.onMapMarkers) cb_.onMapMarkers(*places);
    } else if (auto* trade = std::get_if<Trade>(&*msg)) {
        if (trade->to == id_ && trade->from != id_ && cb_.onTrade) cb_.onTrade(*trade);
    } else if (auto* ping = std::get_if<PartyPing>(&*msg)) {
        if (ping->player != id_ && cb_.onPartyPing) cb_.onPartyPing(*ping);
    } else if (auto* hazard = std::get_if<HazardSpawn>(&*msg)) {
        if (hazard->player != id_ && cb_.onHazard) cb_.onHazard(*hazard);
    } else if (auto* thrown = std::get_if<Thrown>(&*msg)) {
        if (thrown->player != id_ && cb_.onThrown) cb_.onThrown(*thrown);
    } else if (auto* built = std::get_if<WorkshopChange>(&*msg)) {
        if (built->player != id_ && cb_.onWorkshop) cb_.onWorkshop(*built);
    } else if (auto* broke = std::get_if<Destruction>(&*msg)) {
        if (broke->player != id_ && cb_.onDestruction) cb_.onDestruction(*broke);
    } else if (auto* trig = std::get_if<TriggerEnter>(&*msg)) {
        if (trig->trigger && trig->slot <= 1 && cb_.onTrigger) cb_.onTrigger(*trig);
    } else if (auto* box = std::get_if<ContainerChange>(&*msg)) {
        if (box->player != id_ && cb_.onContainer) cb_.onContainer(*box);
    } else if (auto* o = std::get_if<OwnershipChange>(&*msg)) {
        if (!registry_.find(o->id)) registry_.insert({o->id, EntityKind::Npc, o->owner, 0});
        else registry_.setOwner(o->id, o->owner);
        if (o->owner == id_) remote_.erase(o->id);  // we simulate it now
        log(LogLevel::Info, std::format("guest: {} now simulated by player {}{}", o->id, static_cast<int>(o->owner),
                                        o->owner == id_ ? " (us)" : ""));
        if (cb_.onOwnershipChange) cb_.onOwnershipChange(o->id, o->owner);
    } else if (auto* n = std::get_if<NpcSpawn>(&*msg)) {
        // A snapshot may have arrived first (other channel) and made a nameless entry.
        registry_.remove(n->id);
        registry_.insert({n->id, EntityKind::Npc, hostId_, n->refForm, n->baseForm});
        if (cb_.onNpcSpawn) cb_.onNpcSpawn(*n);
    } else if (auto* g = std::get_if<NpcGone>(&*msg)) {
        registry_.remove(g->id);
        remote_.erase(g->id);
        if (cb_.onNpcGone) cb_.onNpcGone(g->id);
    } else if (auto* res = std::get_if<InteractResult>(&*msg)) {
        log(LogLevel::Debug, std::format("guest: action {} on {:08X} by player {} (request {}): {}",
                                         static_cast<int>(res->action), res->refForm, static_cast<int>(res->by),
                                         res->requestId, res->accepted ? "accepted" : "refused"));
        if (cb_.onInteractResult) cb_.onInteractResult(*res);
    } else if (auto* hit = std::get_if<HitEvent>(&*msg)) {
        log(LogLevel::Debug, std::format("guest: hit {} -> {} ({:.1f} damage) for us to apply", hit->attacker,
                                         hit->target, hit->damage));
        if (cb_.onHit) cb_.onHit(*hit);
    } else if (auto* sh = std::get_if<Shots>(&*msg)) {
        const Shots fresh = shotLedger_.fresh(*sh, [&](NetId id) { return !registry_.isOwner(id, id_); });
        if ((!fresh.shots.empty() || !fresh.impacts.empty()) && cb_.onShots) cb_.onShots(fresh.shots, fresh.impacts);
    } else if (auto* ev = std::get_if<AnimEvent>(&*msg)) {
        if (registry_.isOwner(ev->actor, id_)) return;  // ours: we already played it
        if (!events_.firstTime(*ev)) return;             // a copy of one we have
        if (cb_.onAnimEvent) cb_.onAnimEvent(*ev);
    } else if (auto* world = std::get_if<WorldState>(&*msg)) {
        if (cb_.onWorld) cb_.onWorld(*world);
    } else if (auto* area = std::get_if<PlayerArea>(&*msg)) {
        log(LogLevel::Info, std::format("guest: player {} is in area {:08X} now", static_cast<int>(area->player), area->area));
        if (cb_.onArea) cb_.onArea(*area);
    } else if (auto* life = std::get_if<PlayerLife>(&*msg)) {
        log(LogLevel::Info, std::format("guest: player {} is {}", static_cast<int>(life->player), life->down ? "DOWN" : "up again"));
        if (cb_.onLife) cb_.onLife(*life);
    } else if (auto* used = std::get_if<StimpakUsed>(&*msg)) {
        log(LogLevel::Info, std::format("guest: player {} used a stimpak on player {}: {}", static_cast<int>(used->by),
                                        static_cast<int>(used->target), used->revived ? "revived" : "healed"));
        if (cb_.onStimpak) cb_.onStimpak(*used);
    } else if (auto* re = std::get_if<PartyRespawn>(&*msg)) {
        log(LogLevel::Info, std::format("guest: respawn {}: {} to place {:08X}", re->number,
                                        re->player == kNoPlayer ? std::string("the whole party goes")
                                                                : std::format("player {} goes", static_cast<int>(re->player)),
                                        re->place));
        if (cb_.onRespawn) cb_.onRespawn(*re);
    } else if (auto* c = std::get_if<Chat>(&*msg)) {
        if (cb_.onChat) cb_.onChat(*c);
    } else if (auto* look = std::get_if<Appearance>(&*msg)) {
        look->revision = ++lookRevision_;
        log(LogLevel::Info, std::format("guest: look of avatar {}, revision {}, {} head parts", look->avatar,
                                        look->revision, look->headParts.size()));
        appearance_[look->avatar] = *look;
    } else if (auto* gear = std::get_if<Equipment>(&*msg)) {
        gear->revision = ++lookRevision_;
        log(LogLevel::Info, std::format("guest: gear of avatar {}, revision {}, {} items", gear->avatar,
                                        gear->revision, gear->items.size()));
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

void ClientSession::setLife(bool down) {
    ownDown_ = down;
    if (state_ == State::InSession) send(PlayerLife{id_, down});
}
void ClientSession::useStimpak(PlayerId target) {
    if (state_ == State::InSession) send(StimpakRequest{target});
}
void ClientSession::sendFate(std::uint32_t actor, bool dead, bool party) {
    if (state_ == State::InSession && actor) send(ActorFate{id_, actor, dead, party});
}

void ClientSession::claimNpc(std::uint32_t refForm, std::uint32_t baseForm) {
    if (state_ == State::InSession && refForm) send(NpcClaim{refForm, baseForm});
}

void ClientSession::releaseNpc(NetId id) {
    if (state_ != State::InSession || !registry_.isOwner(id, id_)) return;
    const auto* e = registry_.find(id);
    if (!e || e->kind != EntityKind::Npc) return;
    registry_.remove(id);
    sentPast_.erase(id);
    send(NpcGone{id});
}

void ClientSession::sendNpcGear(const NpcGear& gear) {
    if (state_ == State::InSession && registry_.isOwner(gear.npc, id_)) send(gear);
}

void ClientSession::sendNpcLoot(const NpcLoot& loot) {
    if (state_ == State::InSession && loot.actor) send(loot);
}

void ClientSession::setArea(std::uint32_t area) {
    ownArea_ = area;
    if (state_ == State::InSession) send(PlayerArea{id_, area});
}
bool ClientSession::catchUp() {
    if (state_ != State::InSession) return false;
    send(CatchUp{});
    return true;
}
void ClientSession::giveUp() {
    if (state_ == State::InSession) send(RespawnRequest{});
}

bool ClientSession::sendAnimEvent(NetId actor, const std::string& name, Tick tick) {
    if (state_ != State::InSession || name.empty() || !registry_.isOwner(actor, id_)) return false;
    const int copies = std::clamp(cfg_.eventRepeat, 0, 3);
    AnimEvent ev = events_.stamp(AnimEvent{actor, name, tick ? tick : now_}, now_, copies - 1);
    send(ev);
    if (copies > 0) {
        ev.fast = true;
        send(ev);
    }
    return true;
}

std::size_t ClientSession::publishMany(const std::vector<ActorState>& states) {
    if (state_ != State::InSession) return 0;
    std::vector<ActorState> own;
    for (const auto& s : states)
        if (registry_.isOwner(s.id, id_)) own.push_back(s);
    const auto batches = batchWithRepeats(own, sentPast_, cfg_.snapshotRepeat);
    for (const auto& b : batches) send(b);
    return batches.size();
}

void ClientSession::sendObjects(std::vector<ObjectState> objects, bool rest) {
    if (state_ != State::InSession) return;
    for (auto& o : objects) o.owner = id_;
    for (std::size_t i = 0; i < objects.size(); i += kMaxBatchObjects) {
        std::vector<ObjectState> part(objects.begin() + static_cast<std::ptrdiff_t>(i),
                                      objects.begin() + static_cast<std::ptrdiff_t>(std::min(objects.size(), i + kMaxBatchObjects)));
        if (rest) send(ObjectRest{std::move(part)});
        else send(ObjectMoves{std::move(part)});
    }
}

void ClientSession::sendObjectGone(std::uint32_t ref, PlayerId owner) {
    if (state_ == State::InSession) send(ObjectGone{owner == kNoPlayer ? id_ : owner, ref});
}

void ClientSession::sendDestruction(std::uint32_t ref, std::uint8_t stage) {
    if (state_ == State::InSession && ref && stage) send(Destruction{id_, ref, stage});
}

void ClientSession::sendContents(ContainerContents contents) {
    if (state_ != State::InSession || !contents.container) return;
    contents.from = id_;
    send(contents);
}

void ClientSession::sendCollected(std::uint32_t item, std::uint32_t ref) {
    if (state_ == State::InSession && item) send(Collected{id_, item, ref});
}
void ClientSession::sendKillXp(std::uint32_t actor, std::uint16_t xp) {
    if (state_ == State::InSession && actor && xp && xp <= kMaxKillXp) send(KillXp{id_, actor, xp});
}

void ClientSession::sendQuestReward(std::uint32_t item, std::uint32_t count, std::uint32_t quest) {
    const QuestReward r{id_, item, count, quest};
    if (state_ == State::InSession && validQuestReward(r)) send(r);
}

void ClientSession::sendQuest(std::uint32_t quest, QuestChange what, std::uint16_t value) {
    if (state_ == State::InSession && quest && validQuestChange(what)) send(QuestProgress{id_, quest, what, value, false});
}
void ClientSession::sendTrade(Trade trade) {
    if (state_ != State::InSession || !validTradeStep(trade.step) || trade.step == TradeStep::Done) return;
    trade.from = id_;
    send(trade);
}

void ClientSession::sendPartyPing(PartyPing ping) {
    if (state_ != State::InSession || !validPingKind(ping.kind)) return;
    ping.player = id_;
    send(ping);
}

void ClientSession::sendHazard(HazardSpawn hazard) {
    hazard.player = id_;
    if (state_ == State::InSession && validHazard(hazard)) send(hazard);
}
void ClientSession::sendThrown(Thrown thrown) {
    if (state_ != State::InSession || !thrown.number || !validThrowPhase(thrown.phase)) return;
    thrown.player = id_;
    send(thrown);
}
void ClientSession::sendWorkshop(WorkshopChange change) {
    if (state_ != State::InSession || change.what == BuildChange::AllTold || !change.ref) return;
    change.player = id_;
    send(change);
}
void ClientSession::sendFactionState(FactionState f) {
    if (state_ != State::InSession || !f.faction || f.reaction > 3) return;
    f.player = id_;
    send(f);
}
void ClientSession::sendAllyEvent(AllyEvent e) {
    // Who can't die and what a companion carries are the host's word.
    if (state_ != State::InSession || !validAllyEvent(e) || e.kind == AllyKind::Standing) return;
    if (e.kind == AllyKind::Inventory && e.value != 0) return;
    e.player = id_;
    e.items.clear();
    send(e);
}
void ClientSession::sendWorldSwitch(WorldSwitch change) {
    if (state_ != State::InSession || !validWorldSwitch(change)) return;
    change.player = id_;
    send(change);
}
void ClientSession::sendFact(SettlementFact fact) {
    if (state_ != State::InSession || !fact.subject.ref) return;
    if (fact.kind != FactKind::Wire && fact.kind != FactKind::Open && fact.kind != FactKind::Assign) return;
    fact.player = id_;
    send(fact);
}
void ClientSession::sendTimeSkip(float hours) {
    const TimeSkip t{id_, TimeSkipPhase::Asked, hours, 0, 0};
    if (state_ == State::InSession && validTimeSkip(t) && hours > 0.f) send(t);
}

void ClientSession::sendMapMarkers(std::vector<MarkerState> markers) {
    if (state_ != State::InSession || markers.empty()) return;
    if (markers.size() > kMaxMarkersPerMessage) markers.resize(kMaxMarkersPerMessage);
    send(MapMarkers{id_, std::move(markers)});
}

std::size_t ClientSession::sendStateCheck(std::vector<StateEntry> entries) {
    if (state_ != State::InSession) return 0;
    // Only what has the same id in every game: something made while playing does not.
    std::erase_if(entries, [](const StateEntry& e) { return !e.ref || e.ref >= 0xFF000000u || !validStateKind(e.kind); });
    std::size_t sent = 0;
    for (std::size_t i = 0; i < entries.size(); i += kMaxStateEntries) {
        const auto end = std::min(entries.size(), i + kMaxStateEntries);
        send(StateCheck{{entries.begin() + static_cast<std::ptrdiff_t>(i), entries.begin() + static_cast<std::ptrdiff_t>(end)}});
        sent += end - i;
    }
    return sent;
}

void ClientSession::askVote(std::uint32_t quest, std::uint16_t stage) {
    if (state_ != State::InSession || !quest) return;
    PartyVote v;
    v.player = id_;
    v.step = VoteStep::Ask;
    v.quest = quest;
    v.stage = stage;
    send(v);
}
void ClientSession::castVote(std::uint32_t id, bool yes) {
    if (state_ != State::InSession || !id) return;
    PartyVote v;
    v.player = id_;
    v.step = VoteStep::Cast;
    v.id = id;
    v.value = yes ? 1 : 0;
    send(v);
}
void ClientSession::sendLockState(std::uint32_t ref, bool locked) {
    if (state_ == State::InSession && ref) send(LockState{id_, ref, locked});
}

void ClientSession::sendStory(StoryKind kind, std::uint32_t a, std::uint32_t b, float value) {
    const StoryEvent e{id_, kind, a, b, value};
    // Which scenes play is the host's word alone.
    if (state_ == State::InSession && kind != StoryKind::Scene && validStoryEvent(e)) send(e);
}
void ClientSession::sendSuitWear(SuitWear wear) {
    if (state_ != State::InSession) return;
    wear.player = id_;
    if (wear.pieces.size() > kMaxSuitPieces) wear.pieces.resize(kMaxSuitPieces);
    if (wear.core > 100) wear.core = kNoCore;
    send(wear);
}

void ClientSession::sendPaper(std::uint32_t item, PaperWhat what, std::uint32_t ref) {
    const Paper p{id_, item, ref, what};
    if (state_ == State::InSession && validPaper(p)) send(p);
}

void ClientSession::sendPlayerFx(bool light, float slow, std::vector<std::uint32_t> chems) {
    if (state_ != State::InSession) return;
    if (chems.size() > kMaxFxChems) chems.resize(kMaxFxChems);
    ownFx_ = PlayerFx{id_, light, std::isfinite(slow) ? std::clamp(slow, kMinSlow, 1.0f) : 1.0f, std::move(chems)};
    send(*ownFx_);
}

void ClientSession::sendPlayerStatus(PlayerStatus status) {
    if (state_ != State::InSession) return;
    send(tidyStatus(std::move(status), id_));
}

void ClientSession::sendCombatFx(CombatFx fx) {
    fx.player = id_;
    if (state_ == State::InSession && validCombatFx(fx)) send(fx);
}

void ClientSession::sendLimbsOff(std::uint32_t actor, std::uint32_t limbs) {
    limbs &= kLimbBits;
    if (state_ == State::InSession && actor && limbs) send(LimbsOff{id_, actor, limbs});
}

void ClientSession::sendOpenState(std::uint32_t ref, bool open) {
    if (state_ == State::InSession && ref) send(OpenState{id_, ref, open});
}
void ClientSession::sendTrigger(std::uint32_t trigger, std::uint8_t slot) {
    if (state_ == State::InSession && trigger && slot <= 1) send(TriggerEnter{id_, trigger, slot});
}

void ClientSession::sendContainer(std::uint32_t container, std::uint32_t item, std::int32_t count) {
    if (state_ == State::InSession && container && item && count) send(ContainerChange{id_, container, item, count});
}

std::size_t ClientSession::sendShots(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts) {
    if (state_ != State::InSession) return 0;
    std::size_t count = 0;
    auto packets = shotLedger_.outgoing(shots, impacts, [&](NetId id) { return registry_.isOwner(id, id_); }, now_, count);
    for (auto& p : packets) {
        send(p);
        if (cfg_.eventRepeat > 0) {
            p.fast = true;
            send(p);
        }
    }
    return count;
}

std::optional<double> ClientSession::playbackTick(NetId id, double nowTick) const {
    const auto it = remote_.find(id);
    return it == remote_.end() ? std::nullopt : it->second.playbackTick(nowTick);
}

bool ClientSession::publishAppearance(Appearance a) {
    if (state_ != State::InSession) return false;
    a.avatar = avatar_;
    ownLook_ = a;
    send(a);
    return true;
}

bool ClientSession::publishEquipment(Equipment e) {
    if (state_ != State::InSession) return false;
    e.avatar = avatar_;
    ownGear_ = e;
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

std::optional<ActorState> ClientSession::newestRemote(NetId id) const {
    auto it = remote_.find(id);
    if (it == remote_.end()) return std::nullopt;
    const auto newest = it->second.newestTick();
    if (!newest) return std::nullopt;
    return it->second.sample(static_cast<double>(*newest), 0.0);
}

std::vector<NetId> ClientSession::remoteAvatars() const {
    std::vector<NetId> out;
    for (const auto& e : registry_.list(EntityKind::PlayerAvatar))
        if (e.owner != id_) out.push_back(e.id);
    return out;
}

void ClientSession::send(const Message& msg) {
    if (!conn_) return;
    // Before the host welcomed us (and while we try to get back in) only Hello goes out.
    if (state_ != State::InSession && !std::holds_alternative<Hello>(msg)) return;
    if (!toHost_.identity()) {
        // Record ids leave in the host's numbering.
        Message hosts = msg;
        if (!mapForms(hosts, toHost_)) {
            if (++lostOut_ <= 20 || lostOut_ % 500 == 0)
                log(LogLevel::Info, std::format("guest: a {} of ours is about something the host's game doesn't have (a "
                                                "plugin it lacks); not sent ({} so far)",
                                                msgTypeName(encode(msg)[0]), lostOut_));
            return;
        }
        sendEncoded(hosts);
        return;
    }
    sendEncoded(msg);
}

void ClientSession::sendEncoded(const Message& msg) {
    const auto bytes = encode(msg);
    const auto ch = isReliable(msg) ? Channel::Reliable : Channel::Unreliable;
    meter_.countOut(bytes);
    if (cb_.onPacket) cb_.onPacket(PacketTrace{true, hostId_, bytes[0], bytes.size(), ch});
    transport_.send(conn_, bytes, ch);
}

}  // namespace wp
