#include "steam_probe.h"

#include <format>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>

#ifdef ERROR
#    undef ERROR
#endif

namespace wp::plugin::steam {
namespace {

// Flat-API exports by feature. Newer SDKs (1.48+) use versioned accessors such as
// SteamAPI_SteamFriends_v017; older ones export SteamFriends() directly.
constexpr const char* kCore[] = {"SteamAPI_RunCallbacks", "SteamAPI_RegisterCallback", "SteamAPI_UnregisterCallback",
                                 "SteamAPI_RegisterCallResult", "SteamAPI_GetHSteamPipe", "SteamAPI_GetHSteamUser"};
constexpr const char* kFriendsAccessors[] = {"SteamAPI_SteamFriends_v017", "SteamAPI_SteamFriends_v016",
                                             "SteamAPI_SteamFriends_v015", "SteamFriends"};
constexpr const char* kFriendsCalls[] = {"SteamAPI_ISteamFriends_GetPersonaName",
                                         "SteamAPI_ISteamFriends_ActivateGameOverlayInviteDialog",
                                         "SteamAPI_ISteamFriends_GetFriendCount",
                                         "SteamAPI_ISteamFriends_GetFriendGamePlayed"};
constexpr const char* kMatchmakingAccessors[] = {"SteamAPI_SteamMatchmaking_v009", "SteamMatchmaking"};
constexpr const char* kLobbyCalls[] = {"SteamAPI_ISteamMatchmaking_CreateLobby", "SteamAPI_ISteamMatchmaking_JoinLobby",
                                       "SteamAPI_ISteamMatchmaking_LeaveLobby", "SteamAPI_ISteamMatchmaking_SetLobbyData",
                                       "SteamAPI_ISteamMatchmaking_GetLobbyData"};
constexpr const char* kSocketsAccessors[] = {"SteamAPI_SteamNetworkingSockets_SteamAPI_v012",
                                             "SteamAPI_SteamNetworkingSockets_SteamAPI_v011",
                                             "SteamAPI_SteamNetworkingSockets_SteamAPI_v009",
                                             "SteamAPI_SteamNetworkingSockets_v009", "SteamNetworkingSockets"};
constexpr const char* kSocketsCalls[] = {"SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P",
                                         "SteamAPI_ISteamNetworkingSockets_ConnectP2P",
                                         "SteamAPI_ISteamNetworkingSockets_SendMessageToConnection",
                                         "SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnConnection",
                                         "SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess"};

std::string fileVersion(HMODULE mod) {
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleFileNameW(mod, path, MAX_PATH)) return {};
    DWORD dummy = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &dummy);
    if (!size) return {};
    std::vector<char> buf(size);
    if (!GetFileVersionInfoW(path, 0, size, buf.data())) return {};
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) || !fi) return {};
    return std::format("{}.{}.{}.{}", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                       HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
}

}  // namespace

const Info& probe() {
    static Info info;
    static bool done = false;
    if (done) return info;
    done = true;

    HMODULE mod = GetModuleHandleW(L"steam_api64.dll");
    if (!mod) {
        REX::WARN("co-op steam: steam_api64.dll is not loaded (GOG or Game Pass?); direct IP only");
        return info;
    }
    info.loaded = true;
    info.dllVersion = fileVersion(mod);

    auto has = [&](const char* name) {
        const bool ok = GetProcAddress(mod, name) != nullptr;
        (ok ? info.found : info.missing).emplace_back(name);
        return ok;
    };
    auto any = [&](const auto& names) {
        bool ok = false;
        for (const char* n : names) ok = has(n) || ok;
        return ok;
    };
    auto all = [&](const auto& names) {
        bool ok = true;
        for (const char* n : names) ok = has(n) && ok;
        return ok;
    };

    const bool core = all(kCore);
    const bool friendsAcc = any(kFriendsAccessors);
    const bool friendsCalls = all(kFriendsCalls);
    const bool mmAcc = any(kMatchmakingAccessors);
    const bool lobbyCalls = all(kLobbyCalls);
    const bool sockAcc = any(kSocketsAccessors);
    const bool sockCalls = all(kSocketsCalls);
    info.friends = friendsAcc && friendsCalls;
    info.lobbies = core && mmAcc && lobbyCalls;
    info.relay = core && sockAcc && sockCalls;

    // The player's Steam name, to fill in the Co-op window.
    if (friendsAcc && GetProcAddress(mod, "SteamAPI_ISteamFriends_GetPersonaName")) {
        using Accessor = void* (*)();
        using GetName = const char* (*)(void*);
        void* friends = nullptr;
        for (const char* n : kFriendsAccessors)
            if (auto f = reinterpret_cast<Accessor>(GetProcAddress(mod, n))) {
                friends = f();
                if (friends) break;
            }
        auto getName = reinterpret_cast<GetName>(GetProcAddress(mod, "SteamAPI_ISteamFriends_GetPersonaName"));
        if (friends && getName)
            if (const char* name = getName(friends)) info.personaName = name;
    }

    REX::INFO("co-op steam: steam_api64.dll {} - friends {}, lobbies {}, relay {}", info.dllVersion,
              info.friends ? "yes" : "no", info.lobbies ? "yes" : "no", info.relay ? "yes" : "no");
    for (const auto& n : info.found) REX::INFO("co-op steam:   found   {}", n);
    for (const auto& n : info.missing) REX::INFO("co-op steam:   missing {}", n);
    return info;
}

}  // namespace wp::plugin::steam
