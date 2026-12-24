#pragma once
// The host's side of a party vote (see PartyVote in wp/messages.h). Knows nothing about
// Fallout 4: a vote is about a (quest, stage) pair, which the plugin gives its meaning.
//
// Rules (Nick, Dec 15): the most votes win, the host decides a tie, and a player who has
// not answered when the time runs out is not counted.
//  - Whoever asks has voted yes by asking.
//  - The vote closes as soon as every player in the session has answered, or when the time
//    is up. An answer can be changed until then.
//  - A tie goes the way the host voted. A tie the host has not voted in is a no: nothing
//    that cannot be undone happens without a majority or the host's word.
//  - One vote at a time; other asks wait their turn. What the party has said yes to stays
//    said for the session: asking for it again is answered yes at once.
//  - A player who leaves takes their vote along. If the asker leaves, the vote is closed
//    as a no (nobody's game is waiting for the answer any more).
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "wp/messages.h"
#include "wp/types.h"

namespace wp {

class VoteBox {
public:
    // How long a vote stays open, in ticks.
    void setLimit(Tick limit) { limit_ = limit ? limit : 1; }
    // Which player hosts (its vote breaks a tie): not player 0 after a handover.
    void setHost(PlayerId host) { host_ = host; }
    Tick limit() const { return limit_; }

    // Every call returns what to tell every player (the host's own game included), in order.
    // `players`: who is in the session right now, the host included.
    std::vector<PartyVote> ask(PlayerId by, std::uint32_t quest, std::uint16_t stage, Tick now,
                               const std::vector<PlayerId>& players);
    std::vector<PartyVote> cast(PlayerId by, std::uint32_t id, bool yes, Tick now, const std::vector<PlayerId>& players);
    std::vector<PartyVote> left(PlayerId who, Tick now, const std::vector<PlayerId>& players);
    std::vector<PartyVote> update(Tick now, const std::vector<PlayerId>& players);

    // The open vote as an Open message with the time left and the count so far, for a
    // player who joins while it runs.
    std::optional<PartyVote> open(Tick now) const;
    bool carried(std::uint32_t quest, std::uint16_t stage) const { return carried_.count({quest, stage}) != 0; }
    std::size_t waiting() const { return queue_.size(); }

private:
    struct Asked {
        PlayerId      by = kNoPlayer;
        std::uint32_t quest = 0;
        std::uint16_t stage = 0;
    };
    struct Running {
        std::uint32_t            id = 0;
        Asked                    what;
        Tick                     until = 0;
        std::map<PlayerId, bool> votes;
    };
    void count(const std::vector<PlayerId>& players, std::uint8_t& yes, std::uint8_t& no) const;
    void openNext(Tick now, const std::vector<PlayerId>& players, std::vector<PartyVote>& out);
    void closeIfDone(Tick now, const std::vector<PlayerId>& players, bool timeUp, std::vector<PartyVote>& out);
    void close(bool carried, bool tie, Tick now, const std::vector<PlayerId>& players, std::vector<PartyVote>& out);

    Tick                    limit_ = 60 * kTickRate;
    PlayerId                host_ = kHostPlayer;
    std::uint32_t           nextId_ = 0;
    std::optional<Running>  running_;
    std::deque<Asked>       queue_;
    std::set<std::pair<std::uint32_t, std::uint16_t>> carried_;
};

}  // namespace wp
