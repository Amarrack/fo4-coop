#pragma once
// Session layer: join handshake, player slots, ownership enforcement, relaying.
// The host runs HostSession inside its own game; guests run ClientSession.
// Neither knows about Fallout 4: the plugin's Game Adapter plugs in via callbacks.
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "wp/entity_registry.h"
#include "wp/interpolation.h"
#include "wp/messages.h"
#include "wp/transport.h"

namespace wp {

struct SessionConfig {
    std::string   gameVersion = "1.11.240";
    std::string   modVersion = "0.1.0";
    std::uint64_t loadOrderHash = 0;
    std::string   playerName = "Host";
    // Host only: the difficulty every guest is forced onto (see Welcome::difficulty).
    std::uint8_t  difficulty = kDifficultyNormal;
    Tick          heartbeatEvery = kTickRate;        // 1 s
    Tick          timeoutAfter = kTickRate * 10;     // 10 s of silence drops a player
};

struct SessionCallbacks {
    std::function<void(const PlayerInfo&, NetId avatar)> onPlayerJoined;
    std::function<void(PlayerId)>                        onPlayerLeft;
    std::function<void(const ActorState&)>               onActorState;
    std::function<void(NetId, PlayerId)>                 onOwnershipChange;
    // Host: should this interaction succeed? (e.g. is the item still there?)
    // Unset = the session's own door/pickup bookkeeping decides.
    std::function<bool(const InteractRequest&, PlayerId)> validateInteract;
    std::function<void(const InteractResult&)>           onInteractResult;
    // Called on the machine that owns the target. Apply damage there.
    std::function<void(const HitEvent&)>                 onHit;
    std::function<void(const Chat&)>                     onChat;
    std::function<void(const Reject&)>                   onRejected;   // guest only
};

class HostSession {
public:
    HostSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb = {});

    bool start(std::uint16_t port);
    void update(Tick now);

    // Host's own avatar and host-owned NPCs.
    void publish(const ActorState& s);
    NetId spawnNpc(std::uint32_t formId);
    bool transferOwnership(NetId id, PlayerId to);
    // The host's own interactions go through the same rules as guests'.
    InteractResult interact(const InteractRequest& req);
    void sendHit(const HitEvent& hit);
    void sendChat(const std::string& text);
    void kick(PlayerId id);

    NetId avatar() const { return avatar_; }
    const EntityRegistry& registry() const { return registry_; }
    std::vector<PlayerInfo> players() const;
    // The host's difficulty, sent to every guest that joins from now on.
    void setDifficulty(std::uint8_t d) { cfg_.difficulty = d; }

    // The host player's look and gear; also kept for guests who join later.
    void publishAppearance(Appearance a);
    void publishEquipment(Equipment e);
    // Latest look and gear of any player's avatar (revision rises on every change).
    const Appearance* appearanceOf(NetId avatar) const;
    const Equipment* equipmentOf(NetId avatar) const;
    std::size_t droppedSnapshots() const { return droppedSnapshots_; }
    // Smoothed state of an actor owned by a guest.
    std::optional<ActorState> sampleRemote(NetId id, double renderTick) const;
    // Smoothed state now, using the adaptive delay. Use this for drawing.
    std::optional<ActorState> sampleRemoteNow(NetId id, double nowTick) const;
    // Avatars of everyone except the host.
    std::vector<NetId> remoteAvatars() const;

private:
    struct Peer {
        ConnId   conn = 0;
        PlayerId id = kNoPlayer;   // kNoPlayer until Hello is accepted
        std::string name;
        NetId    avatar = kInvalidNetId;
        Tick     lastHeard = 0;
    };

    void onData(Peer& peer, const std::vector<std::uint8_t>& bytes);
    void onHello(Peer& peer, const Hello& hello);
    void onLeave(ConnId conn);
    void reject(Peer& peer, RejectReason reason, std::string detail);
    void sendTo(const Peer& peer, const Message& msg);
    void broadcast(const Message& msg, PlayerId except = kNoPlayer);
    Peer* peerByPlayer(PlayerId id);
    InteractResult decide(const InteractRequest& req, PlayerId by);

    ITransport&       transport_;
    SessionConfig     cfg_;
    SessionCallbacks  cb_;
    EntityRegistry    registry_;
    NetId             avatar_ = kInvalidNetId;
    Tick              now_ = 0;
    Tick              lastHeartbeat_ = 0;
    std::unordered_map<ConnId, Peer> peers_;
    std::unordered_set<std::uint32_t> openDoors_;
    std::unordered_set<std::uint32_t> takenItems_;
    std::size_t       droppedSnapshots_ = 0;
    std::unordered_map<NetId, SnapshotBuffer> remote_;
    std::unordered_map<NetId, Appearance> appearance_;
    std::unordered_map<NetId, Equipment> equipment_;
    std::uint32_t lookRevision_ = 0;
};

class ClientSession {
public:
    enum class State { Idle, Connecting, InSession, Rejected, Disconnected };

    ClientSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb = {});

    bool join(const std::string& address);
    void update(Tick now);
    void leave();

    // Sends a snapshot for an actor this player owns. Returns false if not the owner.
    bool publish(const ActorState& s);
    std::uint16_t requestInteract(InteractRequest req);
    void sendHit(const HitEvent& hit);
    void sendChat(const std::string& text);
    // This player's look and gear. Returns false before the session starts.
    bool publishAppearance(Appearance a);
    bool publishEquipment(Equipment e);
    const Appearance* appearanceOf(NetId avatar) const;
    const Equipment* equipmentOf(NetId avatar) const;

    // Smoothed state of a remote actor, sampled `delayTicks` behind the newest data.
    std::optional<ActorState> sampleRemote(NetId id, double renderTick) const;
    std::optional<ActorState> sampleRemoteNow(NetId id, double nowTick) const;

    State state() const { return state_; }
    // The host's difficulty, known once welcomed. The plugin applies it and keeps it locked.
    std::uint8_t hostDifficulty() const { return hostDifficulty_; }
    PlayerId playerId() const { return id_; }
    NetId avatar() const { return avatar_; }
    const EntityRegistry& registry() const { return registry_; }
    const std::unordered_map<PlayerId, std::string>& players() const { return players_; }
    // Avatars of every other player in the session.
    std::vector<NetId> remoteAvatars() const;

private:
    void onData(const std::vector<std::uint8_t>& bytes);
    void send(const Message& msg);

    ITransport&      transport_;
    SessionConfig    cfg_;
    SessionCallbacks cb_;
    State            state_ = State::Idle;
    ConnId           conn_ = 0;
    PlayerId         id_ = kNoPlayer;
    NetId            avatar_ = kInvalidNetId;
    std::uint8_t     hostDifficulty_ = kDifficultyNormal;
    Tick             now_ = 0;
    Tick             lastHeartbeat_ = 0;
    std::uint16_t    nextRequest_ = 1;
    EntityRegistry   registry_;
    std::unordered_map<PlayerId, std::string> players_;
    std::unordered_map<NetId, SnapshotBuffer> remote_;
    std::unordered_map<NetId, Appearance> appearance_;
    std::unordered_map<NetId, Equipment> equipment_;
    std::uint32_t lookRevision_ = 0;
};

const char* toString(RejectReason r);

}  // namespace wp
