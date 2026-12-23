#include "wp/vote.h"

#include <algorithm>

namespace wp {
namespace {
constexpr std::size_t kMaxWaiting = 8;

bool has(const std::vector<PlayerId>& players, PlayerId p) {
    return std::find(players.begin(), players.end(), p) != players.end();
}
}  // namespace

void VoteBox::count(const std::vector<PlayerId>& players, std::uint8_t& yes, std::uint8_t& no) const {
    yes = no = 0;
    if (!running_) return;
    for (const auto& [who, vote] : running_->votes) {
        if (!has(players, who)) continue;
        if (vote) ++yes;
        else ++no;
    }
}

std::optional<PartyVote> VoteBox::open(Tick now) const {
    if (!running_) return std::nullopt;
    PartyVote v;
    v.player = running_->what.by;
    v.step = VoteStep::Open;
    v.id = running_->id;
    v.quest = running_->what.quest;
    v.stage = running_->what.stage;
    const Tick left = running_->until > now ? running_->until - now : 0;
    v.seconds = static_cast<std::uint16_t>(std::min<Tick>((left + kTickRate - 1) / kTickRate, 0xFFFF));
    return v;
}

std::vector<PartyVote> VoteBox::ask(PlayerId by, std::uint32_t quest, std::uint16_t stage, Tick now,
                                    const std::vector<PlayerId>& players) {
    std::vector<PartyVote> out;
    if (!quest || !has(players, by)) return out;
    if (carried(quest, stage)) {
        // Said yes to earlier this session: the asker's game may go ahead.
        PartyVote v;
        v.player = by;
        v.step = VoteStep::Closed;
        v.quest = quest;
        v.stage = stage;
        v.value = 1;
        out.push_back(v);
        return out;
    }
    if (running_ && running_->what.quest == quest && running_->what.stage == stage) return out;
    for (const auto& q : queue_)
        if (q.quest == quest && q.stage == stage) return out;
    if (queue_.size() >= kMaxWaiting) return out;
    queue_.push_back({by, quest, stage});
    if (!running_) openNext(now, players, out);
    return out;
}

void VoteBox::openNext(Tick now, const std::vector<PlayerId>& players, std::vector<PartyVote>& out) {
    while (!running_ && !queue_.empty()) {
        const Asked what = queue_.front();
        queue_.pop_front();
        if (!has(players, what.by)) continue;  // the asker left while waiting
        Running r;
        r.id = ++nextId_;
        r.what = what;
        r.until = now + limit_;
        r.votes[what.by] = true;
        running_ = std::move(r);
        auto v = *open(now);
        count(players, v.yes, v.no);
        out.push_back(v);
        closeIfDone(now, players, false, out);
    }
}

std::vector<PartyVote> VoteBox::cast(PlayerId by, std::uint32_t id, bool yes, Tick now,
                                     const std::vector<PlayerId>& players) {
    std::vector<PartyVote> out;
    if (!running_ || running_->id != id || !has(players, by)) return out;
    running_->votes[by] = yes;
    PartyVote v;
    v.player = by;
    v.step = VoteStep::Cast;
    v.id = id;
    v.quest = running_->what.quest;
    v.stage = running_->what.stage;
    v.value = yes ? 1 : 0;
    count(players, v.yes, v.no);
    out.push_back(v);
    closeIfDone(now, players, false, out);
    return out;
}

std::vector<PartyVote> VoteBox::left(PlayerId who, Tick now, const std::vector<PlayerId>& players) {
    std::vector<PartyVote> out;
    if (!running_) return out;
    running_->votes.erase(who);
    if (running_->what.by == who) close(false, false, now, players, out);
    else closeIfDone(now, players, false, out);
    return out;
}

std::vector<PartyVote> VoteBox::update(Tick now, const std::vector<PlayerId>& players) {
    std::vector<PartyVote> out;
    if (running_) closeIfDone(now, players, now >= running_->until, out);
    else openNext(now, players, out);
    return out;
}

void VoteBox::closeIfDone(Tick now, const std::vector<PlayerId>& players, bool timeUp, std::vector<PartyVote>& out) {
    if (!running_) return;
    bool everyone = true;
    for (PlayerId p : players)
        if (!running_->votes.count(p)) everyone = false;
    if (!everyone && !timeUp) return;
    std::uint8_t yes = 0, no = 0;
    count(players, yes, no);
    if (yes != no) {
        close(yes > no, false, now, players, out);
        return;
    }
    const auto host = running_->votes.find(kHostPlayer);
    const bool hostVoted = host != running_->votes.end() && has(players, kHostPlayer);
    close(hostVoted && host->second, hostVoted, now, players, out);
}

void VoteBox::close(bool carried, bool tie, Tick now, const std::vector<PlayerId>& players,
                    std::vector<PartyVote>& out) {
    PartyVote v;
    v.player = running_->what.by;
    v.step = VoteStep::Closed;
    v.id = running_->id;
    v.quest = running_->what.quest;
    v.stage = running_->what.stage;
    v.value = carried ? 1 : 0;
    v.tie = tie;
    count(players, v.yes, v.no);
    if (carried) carried_.insert({v.quest, v.stage});
    running_.reset();
    out.push_back(v);
    openNext(now, players, out);
}

}  // namespace wp
