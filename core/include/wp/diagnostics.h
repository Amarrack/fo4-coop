#pragma once
// Diagnostics shared by the sessions, the plugin and the bot: log levels, per-link
// statistics (round trip, loss, traffic by message type) and packet tracing hooks.
// Nothing here knows about Fallout 4.
#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>

#include "wp/messages.h"
#include "wp/transport.h"

namespace wp {

enum class LogLevel : std::uint8_t { Trace = 0, Debug, Info, Warn, Error, Off };

const char* toString(LogLevel l);
// "trace", "debug", "info", "warn"/"warning", "error", "off"; anything else -> fallback.
LogLevel parseLogLevel(const std::string& s, LogLevel fallback);

// Name of a packet's first byte, e.g. "ActorSnapshot"; "type 42" for unknown ones.
std::string msgTypeName(std::uint8_t type);

// One packet sent or received by a session, for tracing at the most verbose level.
struct PacketTrace {
    bool          outgoing = false;
    PlayerId      player = kNoPlayer;  // the other end (host: the guest; guest: kHostPlayer)
    std::uint8_t  type = 0;            // MsgType, first byte of the packet
    std::size_t   bytes = 0;
    Channel       channel = Channel::Unreliable;
};

inline constexpr std::size_t kMsgTypeSlots = 32;

// Health of one connection, as one side sees it.
struct LinkStats {
    PlayerId      player = kNoPlayer;
    double        rttMs = -1;        // last round trip, -1 until the first Pong
    double        rttAvgMs = -1;     // smoothed (1/8 new sample)
    double        rttMinMs = -1;
    double        rttMaxMs = -1;
    double        jitterMs = 0;      // smoothed difference between consecutive round trips
    double        lossPercent = 0;   // unanswered pings among the last 20
    std::uint32_t pingsSent = 0;
    std::uint32_t pongsReceived = 0;
    std::uint64_t packetsIn = 0, packetsOut = 0;
    std::uint64_t bytesIn = 0, bytesOut = 0;
    std::array<std::uint32_t, kMsgTypeSlots> msgsIn{};
    std::array<std::uint32_t, kMsgTypeSlots> msgsOut{};
    std::array<std::uint64_t, kMsgTypeSlots> bytesInByType{};
    std::array<std::uint64_t, kMsgTypeSlots> bytesOutByType{};
};

// Measures one link: sends a Ping every `everyMs`, matches Pongs, and counts traffic.
// A ping with no answer after `lostAfterMs` counts as lost.
class LinkMeter {
public:
    explicit LinkMeter(PlayerId player = kNoPlayer) { stats_.player = player; }

    // A Ping to send now, if one is due.
    std::optional<Ping> due(std::uint32_t nowMs, std::uint32_t everyMs);
    void onPong(const Pong& p, std::uint32_t nowMs);
    void expire(std::uint32_t nowMs, std::uint32_t lostAfterMs = 3000);

    void countIn(const std::vector<std::uint8_t>& bytes);
    void countOut(const std::vector<std::uint8_t>& bytes);

    const LinkStats& stats() const { return stats_; }

private:
    void record(bool answered);

    LinkStats stats_;
    std::uint32_t nextSeq_ = 1;
    std::optional<std::uint32_t> lastPingMs_;
    std::deque<std::pair<std::uint32_t, std::uint32_t>> outstanding_;  // seq, sentMs
    std::deque<bool> window_;                                          // last 20 outcomes
};

// Milliseconds from a steady clock (wraps after ~49 days, which the maths allows for).
std::uint32_t steadyMs();

}  // namespace wp
