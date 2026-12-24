#include "steam_net.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#undef ERROR

#include "wp/messages.h"

namespace wp::plugin::steam {
namespace {

// ---------------------------------------------------------------------------------------
// The few Steamworks layouts we need, written from the public SDK documentation and
// Valve's open GameNetworkingSockets headers (sizes checked against them).

// SteamNetworkingIdentity: type, size, then 128 bytes; a SteamID is type 16, 8 bytes.
struct NetIdentity {
    std::int32_t type = 0;
    std::int32_t size = 0;
    std::uint8_t data[128]{};
};
static_assert(sizeof(NetIdentity) == 136);
constexpr std::int32_t kIdentitySteamId = 16;

NetIdentity identityOf(std::uint64_t steamId) {
    NetIdentity n;
    n.type = kIdentitySteamId;
    n.size = 8;
    std::memcpy(n.data, &steamId, 8);
    return n;
}

std::uint64_t steamIdAt(const void* identity) {
    NetIdentity n;
    std::memcpy(&n, identity, sizeof(n));
    if (n.type != kIdentitySteamId) return 0;
    std::uint64_t id = 0;
    std::memcpy(&id, n.data, 8);
    return id;
}

// SteamNetworkingMessage_t: data pointer at 0, size at 8, sender identity at 16.
constexpr std::size_t kMsgData = 0, kMsgSize = 8, kMsgSender = 16;

// Callback payloads (Windows packing).
struct LobbyEnter {  // LobbyEnter_t, 504
    std::uint64_t lobby;
    std::uint32_t chatPermissions;
    bool          locked;
    std::uint32_t response;  // 1 = success
};
static_assert(sizeof(LobbyEnter) == 24);
struct GameLobbyJoinRequested {  // GameLobbyJoinRequested_t, 333
    std::uint64_t lobby;
    std::uint64_t friendId;
};
constexpr int kLobbyEnterId = 504, kJoinRequestedId = 333;
constexpr int kSessionRequestId = 1251, kSessionFailedId = 1252;
constexpr int kSessionRequestSize = 136, kSessionFailedSize = 696;

// CCallbackBase, as the SDK declares it (same declaration order, so MSVC gives the
// same vtable): Steam calls Run() on these during SteamAPI_RunCallbacks.
class CallbackBase {
public:
    virtual void Run(void* param) = 0;
    virtual void Run(void* param, bool ioFailure, std::uint64_t call) = 0;
    virtual int  GetCallbackSizeBytes() = 0;

protected:
    std::uint8_t flags_ = 0;
    int          id_ = 0;
};

class Callback final : public CallbackBase {
public:
    Callback(int id, int size, std::function<void(const void*)> fn) : size_(size), fn_(std::move(fn)) { id_ = id; }
    void Run(void* param) override { fn_(param); }
    void Run(void* param, bool, std::uint64_t) override { fn_(param); }
    int  GetCallbackSizeBytes() override { return size_; }

private:
    int size_;
    std::function<void(const void*)> fn_;
};

// ---------------------------------------------------------------------------------------
// Functions from steam_api64.dll

struct Api {
    void (*runCallbacks)() = nullptr;
    void (*registerCallback)(CallbackBase*, int) = nullptr;
    void* matchmaking = nullptr;
    void* friends = nullptr;
    void* messages = nullptr;
    void* utils = nullptr;
    std::uint64_t (*createLobby)(void*, int, int) = nullptr;
    std::uint64_t (*joinLobby)(void*, std::uint64_t) = nullptr;
    void (*leaveLobby)(void*, std::uint64_t) = nullptr;
    bool (*setLobbyData)(void*, std::uint64_t, const char*, const char*) = nullptr;
    const char* (*getLobbyData)(void*, std::uint64_t, const char*) = nullptr;
    std::uint64_t (*getLobbyOwner)(void*, std::uint64_t) = nullptr;
    void (*inviteDialog)(void*, std::uint64_t) = nullptr;
    const char* (*friendName)(void*, std::uint64_t) = nullptr;
    int (*sendToUser)(void*, const NetIdentity&, const void*, std::uint32_t, int, int) = nullptr;
    int (*receive)(void*, int, void**, int) = nullptr;
    bool (*accept)(void*, const NetIdentity&) = nullptr;
    bool (*close)(void*, const NetIdentity&) = nullptr;
    void (*release)(void*) = nullptr;
    void (*initRelay)(void*) = nullptr;
    // For the list of friends who host (optional: without them the Join Game screen says so).
    int (*friendCount)(void*, int) = nullptr;
    std::uint64_t (*friendByIndex)(void*, int, int) = nullptr;
    bool (*friendGamePlayed)(void*, std::uint64_t, void*) = nullptr;
    bool (*requestLobbyData)(void*, std::uint64_t) = nullptr;
    int (*lobbyMembers)(void*, std::uint64_t) = nullptr;
    int (*lobbyMemberLimit)(void*, std::uint64_t) = nullptr;
};

// FriendGameInfo_t: the game a friend is in and, if they are in a lobby, which.
struct FriendGameInfo {
    std::uint64_t gameId;   // CGameID: the app id is its low 24 bits
    std::uint32_t gameIp;
    std::uint16_t gamePort;
    std::uint16_t queryPort;
    std::uint64_t lobby;
};
static_assert(sizeof(FriendGameInfo) == 24);
constexpr int kFriendFlagImmediate = 0x04;  // k_EFriendFlagImmediate: regular friends

Api g_api;
bool g_ready = false;
bool g_tried = false;

template <class F>
bool load(HMODULE mod, F& out, const char* name, std::vector<std::string>& missing) {
    out = reinterpret_cast<F>(GetProcAddress(mod, name));
    if (!out) missing.emplace_back(name);
    return out != nullptr;
}

void* accessor(HMODULE mod, std::initializer_list<const char*> names, std::vector<std::string>& missing) {
    for (const char* n : names)
        if (auto f = reinterpret_cast<void* (*)()>(GetProcAddress(mod, n)))
            if (void* p = f()) return p;
    missing.emplace_back(*names.begin());
    return nullptr;
}

// ---------------------------------------------------------------------------------------
// Transport state, shared by the Steam callbacks (game thread) and the session (worker).

constexpr int kChannel = 0;
constexpr int kSendUnreliable = 0, kSendReliable = 8, kSendAutoRestart = 32;
constexpr int kResultOk = 1;

struct TransportState {
    std::mutex m;
    bool listening = false;
    std::unordered_map<std::uint64_t, ConnId> byId;
    std::unordered_map<ConnId, std::uint64_t> bySteam;
    ConnId next = 1;
    std::deque<TransportEvent> events;
    // Sessions we are done with, and when Steam is told to close them. Closing at once
    // throws away what was just sent: a host's "you can't join because ..." never arrived
    // and the guest sat at "connecting" (fourth Steam test).
    std::vector<std::pair<std::uint64_t, std::chrono::steady_clock::time_point>> closing;

    ConnId add(std::uint64_t id) {
        const ConnId c = next++;
        byId[id] = c;
        bySteam[c] = id;
        return c;
    }
};
std::mutex g_stateMutex;
TransportState* g_state = nullptr;

class SteamTransport final : public ITransport {
public:
    SteamTransport() {
        std::scoped_lock l(g_stateMutex);
        g_state = &state_;
    }
    ~SteamTransport() override {
        {
            std::scoped_lock l(g_stateMutex);
            g_state = nullptr;
        }
        for (const auto& [id, conn] : state_.byId) g_api.close(g_api.messages, identityOf(id));
        for (const auto& [id, when] : state_.closing) g_api.close(g_api.messages, identityOf(id));
    }

    bool listen(std::uint16_t) override {
        std::scoped_lock l(state_.m);
        state_.listening = true;
        LOG_I(Steam, "accepting players over Steam");
        return true;
    }

    ConnId connect(const std::string& address) override {
        if (!address.starts_with(kAddressPrefix)) return 0;
        std::uint64_t id = 0;
        try {
            id = std::stoull(address.substr(std::strlen(kAddressPrefix)));
        } catch (...) {
            return 0;
        }
        if (!id) return 0;
        std::scoped_lock l(state_.m);
        if (const auto it = state_.byId.find(id); it != state_.byId.end()) return it->second;
        const ConnId c = state_.add(id);
        // Steam opens the session with the first message; the session's Hello is that.
        state_.events.push_back({TransportEvent::Type::Connected, c, {}});
        LOG_I(Steam, "connecting to {} over Steam", id);
        return c;
    }

    bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) override {
        std::uint64_t id = 0;
        {
            std::scoped_lock l(state_.m);
            const auto it = state_.bySteam.find(conn);
            if (it == state_.bySteam.end()) return false;
            id = it->second;
        }
        const int flags = (ch == Channel::Reliable ? kSendReliable : kSendUnreliable) | kSendAutoRestart;
        const int r = g_api.sendToUser(g_api.messages, identityOf(id), bytes.data(),
                                       static_cast<std::uint32_t>(bytes.size()), flags, kChannel);
        return r == kResultOk;
    }

    void disconnect(ConnId conn) override {
        std::uint64_t id = 0;
        {
            std::scoped_lock l(state_.m);
            const auto it = state_.bySteam.find(conn);
            if (it == state_.bySteam.end()) return;
            id = it->second;
            state_.bySteam.erase(it);
            state_.byId.erase(id);
            // Two seconds for the last messages (a rejection, a goodbye) to get through.
            state_.closing.emplace_back(id, std::chrono::steady_clock::now() + std::chrono::seconds(2));
        }
    }

    std::string peerAddress(ConnId conn, std::uint16_t) override {
        std::scoped_lock l(state_.m);
        const auto it = state_.bySteam.find(conn);
        return it == state_.bySteam.end() ? std::string() : std::format("{}{}", kAddressPrefix, it->second);
    }

    bool poll(TransportEvent& out) override {
        std::scoped_lock l(state_.m);
        if (!state_.closing.empty()) {
            const auto now = std::chrono::steady_clock::now();
            std::erase_if(state_.closing, [&](const auto& c) {
                if (now < c.second) return false;
                // Unless the same player is connected again by now.
                if (!state_.byId.contains(c.first)) g_api.close(g_api.messages, identityOf(c.first));
                return true;
            });
        }
        if (state_.events.empty()) receive();
        if (state_.events.empty()) return false;
        out = std::move(state_.events.front());
        state_.events.pop_front();
        return true;
    }

private:
    // Moves waiting messages into events. Caller holds state_.m.
    void receive() {
        void* msgs[32];
        const int n = g_api.receive(g_api.messages, kChannel, msgs, 32);
        for (int i = 0; i < n; ++i) {
            auto* base = static_cast<std::uint8_t*>(msgs[i]);
            const std::uint64_t from = steamIdAt(base + kMsgSender);
            void* data = nullptr;
            int size = 0;
            std::memcpy(&data, base + kMsgData, sizeof(data));
            std::memcpy(&size, base + kMsgSize, sizeof(size));
            ConnId c = 0;
            const bool goodbye = std::any_of(state_.closing.begin(), state_.closing.end(),
                                             [&](const auto& x) { return x.first == from; });
            if (const auto it = state_.byId.find(from); it != state_.byId.end()) c = it->second;
            else if (goodbye) {
                // Still talking to a session we are closing: not a new player.
            } else if (state_.listening && from) {
                c = state_.add(from);
                state_.events.push_back({TransportEvent::Type::Connected, c, {}});
                LOG_I(Steam, "{} connected over Steam", from);
            }
            if (c && data && size > 0) {
                const auto* p = static_cast<const std::uint8_t*>(data);
                state_.events.push_back({TransportEvent::Type::Data, c, std::vector<std::uint8_t>(p, p + size)});
            }
            g_api.release(msgs[i]);
        }
    }

    TransportState state_;
};

// ---------------------------------------------------------------------------------------
// Lobby

std::atomic<std::uint64_t> g_lobby = 0;  // read by the Co-op window too
bool g_creating = false;
bool g_hosting = false;
std::uint64_t g_pendingLobby = 0;  // from the command line, joined once in game
std::function<void(const std::string&, const std::string&)> g_onJoin;
std::function<void(const std::string&, int)>                g_onJoinRefused;
std::function<void(int)>                                    g_onJoinFailed;
std::vector<std::unique_ptr<Callback>> g_callbacks;

void onLobbyEnter(const void* p) {
    LobbyEnter e;
    std::memcpy(&e, p, sizeof(e));
    if (e.response != 1) {
        LOG_W(Steam, "could not enter lobby {} (response {})", e.lobby, e.response);
        const bool ownLobby = std::exchange(g_creating, false);
        if (!ownLobby && g_onJoinFailed) g_onJoinFailed(static_cast<int>(e.response));
        return;
    }
    g_lobby = e.lobby;
    if (g_creating) {
        g_creating = false;
        g_hosting = true;
        g_api.setLobbyData(g_api.matchmaking, e.lobby, "wp_game", "WastelandParty");
        g_api.setLobbyData(g_api.matchmaking, e.lobby, "wp_proto", std::to_string(kProtocolVersion).c_str());
        LOG_I(Steam, "lobby {} is open; friends can join from Steam", e.lobby);
        return;
    }
    // We joined someone else's lobby: connect to its owner.
    const std::uint64_t owner = g_api.getLobbyOwner(g_api.matchmaking, e.lobby);
    const char* game = g_api.getLobbyData(g_api.matchmaking, e.lobby, "wp_game");
    const char* proto = g_api.getLobbyData(g_api.matchmaking, e.lobby, "wp_proto");
    const char* name = g_api.friendName ? g_api.friendName(g_api.friends, owner) : "";
    LOG_I(Steam, "entered lobby {} of {} ({}), game '{}', protocol '{}'", e.lobby, owner, name ? name : "",
              game ? game : "", proto ? proto : "");
    if (!owner) return;
    // Another version of the mod can't play with ours: said here, before any connecting.
    if (const int theirs = proto && *proto ? std::atoi(proto) : 0; theirs != 0 && theirs != static_cast<int>(kProtocolVersion)) {
        LOG_W(Steam, "not joining {}: their mod speaks protocol {}, ours {}; both players need the same version", owner, theirs,
              static_cast<int>(kProtocolVersion));
        const std::string hostName = name ? name : "";
        leaveLobby();
        if (g_onJoinRefused) g_onJoinRefused(hostName, theirs);
        return;
    }
    if (g_onJoin) g_onJoin(std::format("{}{}", kAddressPrefix, owner), name ? name : "");
}

void onJoinRequested(const void* p) {
    GameLobbyJoinRequested r;
    std::memcpy(&r, p, sizeof(r));
    LOG_I(Steam, "invite accepted: joining lobby {} (from {})", r.lobby, r.friendId);
    if (g_lobby) leaveLobby();
    g_api.joinLobby(g_api.matchmaking, r.lobby);
}

void onSessionRequest(const void* p) {
    const std::uint64_t id = steamIdAt(p);
    std::scoped_lock l(g_stateMutex);
    if (!g_state || !id) return;
    std::scoped_lock l2(g_state->m);
    if (g_state->listening || g_state->byId.contains(id)) {
        g_api.accept(g_api.messages, identityOf(id));
        LOG_I(Steam, "accepted a session from {}", id);
    } else {
        LOG_I(Steam, "ignored a session from {} (not hosting)", id);
    }
}

void onSessionFailed(const void* p) {
    const std::uint64_t id = steamIdAt(p);  // SteamNetConnectionInfo_t starts with the remote identity
    std::scoped_lock l(g_stateMutex);
    if (!g_state || !id) return;
    std::scoped_lock l2(g_state->m);
    const auto it = g_state->byId.find(id);
    if (it == g_state->byId.end()) return;
    LOG_W(Steam, "the connection to {} failed", id);
    g_state->events.push_back({TransportEvent::Type::Disconnected, it->second, {}});
    g_state->bySteam.erase(it->second);
    g_state->byId.erase(it);
}

}  // namespace

bool netInit() {
    if (g_tried) return g_ready;
    g_tried = true;
    HMODULE mod = GetModuleHandleW(L"steam_api64.dll");
    if (!mod) {
        LOG_I(Steam, "no steam_api64.dll; Steam invites and relay are off");
        return false;
    }
    std::vector<std::string> missing;
    bool ok = true;
    ok &= load(mod, g_api.runCallbacks, "SteamAPI_RunCallbacks", missing);
    ok &= load(mod, g_api.registerCallback, "SteamAPI_RegisterCallback", missing);
    ok &= load(mod, g_api.createLobby, "SteamAPI_ISteamMatchmaking_CreateLobby", missing);
    ok &= load(mod, g_api.joinLobby, "SteamAPI_ISteamMatchmaking_JoinLobby", missing);
    ok &= load(mod, g_api.leaveLobby, "SteamAPI_ISteamMatchmaking_LeaveLobby", missing);
    ok &= load(mod, g_api.setLobbyData, "SteamAPI_ISteamMatchmaking_SetLobbyData", missing);
    ok &= load(mod, g_api.getLobbyData, "SteamAPI_ISteamMatchmaking_GetLobbyData", missing);
    ok &= load(mod, g_api.getLobbyOwner, "SteamAPI_ISteamMatchmaking_GetLobbyOwner", missing);
    ok &= load(mod, g_api.inviteDialog, "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog", missing);
    load(mod, g_api.friendName, "SteamAPI_ISteamFriends_GetFriendPersonaName", missing);  // optional
    {
        std::vector<std::string> optional;  // the friends list of the Join Game screen
        load(mod, g_api.friendCount, "SteamAPI_ISteamFriends_GetFriendCount", optional);
        load(mod, g_api.friendByIndex, "SteamAPI_ISteamFriends_GetFriendByIndex", optional);
        load(mod, g_api.friendGamePlayed, "SteamAPI_ISteamFriends_GetFriendGamePlayed", optional);
        load(mod, g_api.requestLobbyData, "SteamAPI_ISteamMatchmaking_RequestLobbyData", optional);
        load(mod, g_api.lobbyMembers, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers", optional);
        load(mod, g_api.lobbyMemberLimit, "SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit", optional);
        for (const auto& n : optional) LOG_W(Steam, "missing {} (the list of friends who host is off)", n);
    }
    ok &= load(mod, g_api.sendToUser, "SteamAPI_ISteamNetworkingMessages_SendMessageToUser", missing);
    ok &= load(mod, g_api.receive, "SteamAPI_ISteamNetworkingMessages_ReceiveMessagesOnChannel", missing);
    ok &= load(mod, g_api.accept, "SteamAPI_ISteamNetworkingMessages_AcceptSessionWithUser", missing);
    ok &= load(mod, g_api.close, "SteamAPI_ISteamNetworkingMessages_CloseSessionWithUser", missing);
    ok &= load(mod, g_api.release, "SteamAPI_SteamNetworkingMessage_t_Release", missing);
    ok &= load(mod, g_api.initRelay, "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess", missing);
    if (ok) {
        g_api.matchmaking = accessor(mod, {"SteamAPI_SteamMatchmaking_v009"}, missing);
        g_api.friends = accessor(mod, {"SteamAPI_SteamFriends_v017", "SteamAPI_SteamFriends_v016", "SteamAPI_SteamFriends_v015"}, missing);
        g_api.messages = accessor(mod, {"SteamAPI_SteamNetworkingMessages_SteamAPI_v002"}, missing);
        g_api.utils = accessor(mod, {"SteamAPI_SteamNetworkingUtils_SteamAPI_v004", "SteamAPI_SteamNetworkingUtils_SteamAPI_v003"}, missing);
        ok = g_api.matchmaking && g_api.friends && g_api.messages && g_api.utils;
    }
    for (const auto& n : missing) LOG_W(Steam, "missing {}", n);
    if (!ok) {
        LOG_W(Steam, "Steam invites and relay are off (this steam_api64.dll lacks what they need)");
        return false;
    }
    g_api.initRelay(g_api.utils);  // start finding relays now, so the first connection is quick
    const std::pair<int, std::pair<int, void (*)(const void*)>> callbacks[] = {
        {kLobbyEnterId, {static_cast<int>(sizeof(LobbyEnter)), onLobbyEnter}},
        {kJoinRequestedId, {static_cast<int>(sizeof(GameLobbyJoinRequested)), onJoinRequested}},
        {kSessionRequestId, {kSessionRequestSize, onSessionRequest}},
        {kSessionFailedId, {kSessionFailedSize, onSessionFailed}},
    };
    for (const auto& [id, info] : callbacks) {
        auto cb = std::make_unique<Callback>(id, info.first, info.second);
        g_api.registerCallback(cb.get(), id);
        g_callbacks.push_back(std::move(cb));
    }
    g_ready = true;
    LOG_I(Steam, "lobbies, invites and relay ready");
    return true;
}

bool netAvailable() { return g_ready; }

void pump() {
    if (!g_ready) return;
    g_api.runCallbacks();
    if (g_pendingLobby) {
        const auto lobby = std::exchange(g_pendingLobby, 0);
        LOG_I(Steam, "joining lobby {} from the command line", lobby);
        g_api.joinLobby(g_api.matchmaking, lobby);
    }
}

std::unique_ptr<ITransport> makeSteamTransport() {
    if (!g_ready) return nullptr;
    return std::make_unique<SteamTransport>();
}

void hostLobby(int maxMembers) {
    if (!g_ready || g_lobby || g_creating) return;
    g_creating = true;
    g_api.createLobby(g_api.matchmaking, 1 /* friends only */, maxMembers);
    LOG_I(Steam, "creating a friends-only lobby for {}", maxMembers);
}

void leaveLobby() {
    if (!g_ready || !g_lobby) return;
    g_api.leaveLobby(g_api.matchmaking, g_lobby);
    LOG_I(Steam, "left lobby {}", g_lobby.load());
    g_lobby = 0;
    g_hosting = false;
}

bool inLobby() { return g_lobby != 0; }

bool openInviteDialog() {
    if (!g_ready || !g_lobby) return false;
    g_api.inviteDialog(g_api.friends, g_lobby);
    return true;
}

bool canListFriends() {
    return g_ready && g_api.friendCount && g_api.friendByIndex && g_api.friendGamePlayed && g_api.requestLobbyData;
}

std::vector<HostingFriend> hostingFriends() {
    std::vector<HostingFriend> out;
    if (!canListFriends()) return out;
    // Asked for once, then again every five seconds until the details are there.
    static std::mutex mtx;
    static std::unordered_map<std::uint64_t, std::chrono::steady_clock::time_point> asked;
    static int logged = 0;
    std::scoped_lock l(mtx);
    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t ownLobby = g_lobby;
    const int count = std::clamp(g_api.friendCount(g_api.friends, kFriendFlagImmediate), 0, 5000);
    for (int i = 0; i < count; ++i) {
        const std::uint64_t id = g_api.friendByIndex(g_api.friends, i, kFriendFlagImmediate);
        FriendGameInfo info{};
        if (!id || !g_api.friendGamePlayed(g_api.friends, id, &info) || !info.lobby || info.lobby == ownLobby) continue;
        HostingFriend f;
        f.id = id;
        f.lobby = info.lobby;
        if (const char* name = g_api.friendName ? g_api.friendName(g_api.friends, id) : nullptr) f.name = name;
        const char* game = g_api.getLobbyData(g_api.matchmaking, info.lobby, "wp_game");
        const char* proto = g_api.getLobbyData(g_api.matchmaking, info.lobby, "wp_proto");
        f.known = game && *game;
        f.ours = f.known && std::strcmp(game, "WastelandParty") == 0;
        f.protocol = proto && *proto ? std::atoi(proto) : 0;
        if (f.known) {
            if (g_api.lobbyMembers) f.players = g_api.lobbyMembers(g_api.matchmaking, info.lobby);
            if (g_api.lobbyMemberLimit) f.maxPlayers = g_api.lobbyMemberLimit(g_api.matchmaking, info.lobby);
            // The lobby's owner hosts; a friend who is a guest in it is listed under the host's name.
            if (const std::uint64_t owner = g_api.getLobbyOwner(g_api.matchmaking, info.lobby); owner && owner != id) {
                if (std::any_of(out.begin(), out.end(), [&](const HostingFriend& o) { return o.lobby == info.lobby; })) continue;
                if (const char* name = g_api.friendName ? g_api.friendName(g_api.friends, owner) : nullptr; name && *name)
                    f.name = std::format("{} (with {})", name, f.name);
            } else {
                std::erase_if(out, [&](const HostingFriend& o) { return o.lobby == info.lobby; });
            }
        } else if (auto& at = asked[info.lobby]; at == std::chrono::steady_clock::time_point{} || now - at > std::chrono::seconds(5)) {
            at = now;
            const bool sent = g_api.requestLobbyData(g_api.matchmaking, info.lobby);
            if (logged < 40) {
                ++logged;
                LOG_I(Steam, "friend {} ({}) is in lobby {} (game {}); asked Steam for its details: {}", id, f.name, info.lobby,
                      info.gameId & 0xFFFFFF, sent ? "sent" : "refused");
            }
        }
        out.push_back(std::move(f));
    }
    return out;
}

void joinLobby(std::uint64_t lobby) {
    if (!g_ready || !lobby) return;
    if (g_lobby == lobby) return;
    if (g_lobby) leaveLobby();
    LOG_I(Steam, "joining lobby {} from the Join Game screen", lobby);
    g_api.joinLobby(g_api.matchmaking, lobby);
}

void setJoinHandler(std::function<void(const std::string&, const std::string&)> handler) {
    g_onJoin = std::move(handler);
}

void setJoinFailedHandler(std::function<void(int)> handler) { g_onJoinFailed = std::move(handler); }

void setJoinRefusedHandler(std::function<void(const std::string&, int)> handler) { g_onJoinRefused = std::move(handler); }

void checkCommandLine() {
    const std::string cmd = GetCommandLineA();
    const auto at = cmd.find("+connect_lobby");
    if (at == std::string::npos) return;
    try {
        g_pendingLobby = std::stoull(cmd.substr(at + std::strlen("+connect_lobby")));
        LOG_I(Steam, "started from an invite to lobby {}", g_pendingLobby);
    } catch (...) {
    }
}

}  // namespace wp::plugin::steam
