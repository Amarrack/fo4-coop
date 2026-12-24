#pragma once
// Runs the network session on its own thread and talks to the game thread only
// through main_thread::post, so no game object is touched off the main thread.
// The Co-op window and party frames read a copy of the session's status.
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "settings.h"
#include "wp/types.h"

namespace wp::plugin {

struct PartyMember {
    PlayerId    id = kNoPlayer;
    std::string name;
    float       health = 1.0f;  // 0..1
    bool        isHost = false;
    bool        isLocal = false;
    bool        sneaking = false;
    bool        down = false;   // out of health, waiting for a stimpak
    bool        elsewhere = false;  // in another area than us (indoors while we are outdoors, ...)
    std::string where;              // elsewhere in a DLC's region: its name ("Far Harbor"), else empty
};

struct CoopStatus {
    enum class Mode { Off, Hosting, Connecting, InSession, Rejected, Disconnected, Blocked, Reconnecting };
    Mode                     mode = Mode::Off;
    std::string              detail;        // reject reason, error text
    std::vector<PartyMember> party;         // local player first
    std::vector<std::string> chat;          // newest last, capped
    std::uint8_t             hostDifficulty = 255;  // 255 = unknown
    std::uint8_t             ownDifficulty = 255;
};

const char* difficultyName(std::uint8_t d);

class CoopService {
public:
    static CoopService& get();

    // Defaults for the Co-op window and INI auto-start, from WastelandParty.ini.
    void configure(const Settings& s);
    const Settings& settings() const { return base_; }
    // Keeps what the player typed in the Co-op window, and writes it to the INI.
    void remember(const std::string& name, const std::string& address, std::uint16_t port);

    void start(const Settings& s);   // no-op if mode=off; restarts if already running
    void host(std::uint16_t port, const std::string& name);
    void join(const std::string& address, const std::string& name);
    void stop();
    bool running() const;
    // A join that could not even start (the host's lobby runs another version of the mod):
    // shown in the Co-op window, the chat and as a message on screen. Any thread.
    void joinProblem(const std::string& text);

    void sendChat(const std::string& text);
    CoopStatus status() const;

    ~CoopService();

    // Used by the worker thread.
    void publishStatus(CoopStatus s);
    void addChatLine(std::string line);
    std::vector<std::string> takeOutgoingChat();

private:
    void stopSession();  // ends the session but keeps the Steam lobby (a new one may be starting)
    struct Impl;
    mutable std::mutex      lifecycle_;
    std::unique_ptr<Impl>   impl_;
    Settings                base_;

    mutable std::mutex       shared_;
    CoopStatus               status_;
    std::vector<std::string> chatLog_;
    std::vector<std::string> outbox_;
};

}  // namespace wp::plugin
