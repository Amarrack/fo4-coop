#include "wp/diagnostics.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>

namespace wp {

const char* toString(LogLevel l) {
    switch (l) {
        case LogLevel::Trace: return "trace";
        case LogLevel::Debug: return "debug";
        case LogLevel::Info: return "info";
        case LogLevel::Warn: return "warn";
        case LogLevel::Error: return "error";
        case LogLevel::Off: return "off";
    }
    return "?";
}

LogLevel parseLogLevel(const std::string& in, LogLevel fallback) {
    std::string s;
    for (char c : in) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (s == "trace" || s == "verbose" || s == "all") return LogLevel::Trace;
    if (s == "debug") return LogLevel::Debug;
    if (s == "info") return LogLevel::Info;
    if (s == "warn" || s == "warning") return LogLevel::Warn;
    if (s == "error") return LogLevel::Error;
    if (s == "off" || s == "none") return LogLevel::Off;
    return fallback;
}

std::string msgTypeName(std::uint8_t type) {
    switch (static_cast<MsgType>(type)) {
        case MsgType::Hello: return "Hello";
        case MsgType::Welcome: return "Welcome";
        case MsgType::Reject: return "Reject";
        case MsgType::PlayerJoined: return "PlayerJoined";
        case MsgType::PlayerLeft: return "PlayerLeft";
        case MsgType::Heartbeat: return "Heartbeat";
        case MsgType::ActorSnapshot: return "ActorSnapshot";
        case MsgType::OwnershipChange: return "OwnershipChange";
        case MsgType::InteractRequest: return "InteractRequest";
        case MsgType::InteractResult: return "InteractResult";
        case MsgType::HitEvent: return "HitEvent";
        case MsgType::Chat: return "Chat";
        case MsgType::Appearance: return "Appearance";
        case MsgType::Equipment: return "Equipment";
        case MsgType::Ping: return "Ping";
        case MsgType::Pong: return "Pong";
        case MsgType::AnimEvent: return "AnimEvent";
        case MsgType::NpcSpawn: return "NpcSpawn";
        case MsgType::NpcGone: return "NpcGone";
        case MsgType::SnapshotBatch: return "SnapshotBatch";
        case MsgType::ObjectMoves: return "ObjectMoves";
        case MsgType::ObjectRest: return "ObjectRest";
        case MsgType::ObjectGone: return "ObjectGone";
        case MsgType::Shots: return "Shots";
        case MsgType::WorldState: return "WorldState";
        case MsgType::PlayerLife: return "PlayerLife";
        case MsgType::StimpakRequest: return "StimpakRequest";
        case MsgType::StimpakUsed: return "StimpakUsed";
        case MsgType::RespawnRequest: return "RespawnRequest";
        case MsgType::PartyRespawn: return "PartyRespawn";
        case MsgType::PlayerArea: return "PlayerArea";
        case MsgType::ContainerChange: return "ContainerChange";
        case MsgType::ContainerContents: return "ContainerContents";
        case MsgType::Collected: return "Collected";
        case MsgType::OpenState: return "OpenState";
        case MsgType::LockState: return "LockState";
        case MsgType::FactionState: return "FactionState";
        case MsgType::StoryEvent: return "StoryEvent";
        case MsgType::WorldSwitch: return "WorldSwitch";
        case MsgType::SettlementFact: return "SettlementFact";
        case MsgType::TimeSkip: return "TimeSkip";
        case MsgType::MapMarkers: return "MapMarkers";
        case MsgType::StateCheck: return "StateCheck";
        case MsgType::StateFix: return "StateFix";
        case MsgType::Trade: return "Trade";
        case MsgType::PartyPing: return "PartyPing";
        case MsgType::Succession: return "Succession";
        case MsgType::HandoverState: return "HandoverState";
        case MsgType::HostHandover: return "HostHandover";
        case MsgType::PartyVote: return "PartyVote";
        case MsgType::ZoneStates: return "ZoneStates";
        case MsgType::PlaceStates: return "PlaceStates";
        case MsgType::NpcLoot: return "NpcLoot";
        case MsgType::ActorFate: return "ActorFate";
        case MsgType::Stewards: return "Stewards";
        case MsgType::NpcClaim: return "NpcClaim";
        case MsgType::TriggerEnter: return "TriggerEnter";
        case MsgType::Destruction: return "Destruction";
        case MsgType::QuestProgress: return "QuestProgress";
        case MsgType::RadioLine: return "RadioLine";
        case MsgType::KillXp: return "KillXp";
        case MsgType::PartyScaling: return "PartyScaling";
        case MsgType::QuestReward: return "QuestReward";
        case MsgType::CatchUp: return "CatchUp";
        case MsgType::NpcGear: return "NpcGear";
        case MsgType::WorkshopChange: return "WorkshopChange";
        case MsgType::Thrown: return "Thrown";
        case MsgType::HazardSpawn: return "HazardSpawn";
        case MsgType::Encounter: return "Encounter";
        case MsgType::PlayerFx: return "PlayerFx";
        case MsgType::LimbsOff: return "LimbsOff";
        case MsgType::SuitWear: return "SuitWear";
        case MsgType::Paper: return "Paper";
        case MsgType::Mutation: return "Mutation";
        case MsgType::CampaignMark: return "CampaignMark";
        case MsgType::AllyEvent: return "AllyEvent";
        case MsgType::PlayerStatus: return "PlayerStatus";
        case MsgType::CombatFx: return "CombatFx";
    }
    return "type " + std::to_string(type);
}

std::uint32_t steadyMs() {
    using namespace std::chrono;
    return static_cast<std::uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::optional<Ping> LinkMeter::due(std::uint32_t nowMs, std::uint32_t everyMs) {
    if (lastPingMs_ && nowMs - *lastPingMs_ < everyMs) return std::nullopt;
    lastPingMs_ = nowMs;
    Ping p{nextSeq_++, nowMs};
    outstanding_.emplace_back(p.seq, p.sentMs);
    ++stats_.pingsSent;
    return p;
}

void LinkMeter::onPong(const Pong& p, std::uint32_t nowMs) {
    auto it = std::find_if(outstanding_.begin(), outstanding_.end(), [&](auto& o) { return o.first == p.seq; });
    if (it == outstanding_.end()) return;  // late (already counted lost) or never sent
    outstanding_.erase(it);
    ++stats_.pongsReceived;
    record(true);

    const double rtt = static_cast<double>(nowMs - p.sentMs);
    if (stats_.rttMs >= 0) stats_.jitterMs += (std::abs(rtt - stats_.rttMs) - stats_.jitterMs) / 8.0;
    stats_.rttMs = rtt;
    stats_.rttAvgMs = stats_.rttAvgMs < 0 ? rtt : stats_.rttAvgMs + (rtt - stats_.rttAvgMs) / 8.0;
    stats_.rttMinMs = stats_.rttMinMs < 0 ? rtt : std::min(stats_.rttMinMs, rtt);
    stats_.rttMaxMs = std::max(stats_.rttMaxMs, rtt);
}

void LinkMeter::expire(std::uint32_t nowMs, std::uint32_t lostAfterMs) {
    while (!outstanding_.empty() && nowMs - outstanding_.front().second > lostAfterMs) {
        outstanding_.pop_front();
        record(false);
    }
}

void LinkMeter::record(bool answered) {
    window_.push_back(answered);
    while (window_.size() > 20) window_.pop_front();
    const auto lost = std::count(window_.begin(), window_.end(), false);
    stats_.lossPercent = 100.0 * static_cast<double>(lost) / static_cast<double>(window_.size());
}

void LinkMeter::countIn(const std::vector<std::uint8_t>& bytes) {
    ++stats_.packetsIn;
    stats_.bytesIn += bytes.size();
    if (!bytes.empty() && bytes[0] < kMsgTypeSlots) {
        ++stats_.msgsIn[bytes[0]];
        stats_.bytesInByType[bytes[0]] += bytes.size();
    }
}

void LinkMeter::countOut(const std::vector<std::uint8_t>& bytes) {
    ++stats_.packetsOut;
    stats_.bytesOut += bytes.size();
    if (!bytes.empty() && bytes[0] < kMsgTypeSlots) {
        ++stats_.msgsOut[bytes[0]];
        stats_.bytesOutByType[bytes[0]] += bytes.size();
    }
}

}  // namespace wp
