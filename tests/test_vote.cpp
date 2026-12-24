#include <doctest/doctest.h>

#include "wp/vote.h"

using namespace wp;

namespace {
constexpr PlayerId kGuest = 2, kThird = 3, kFourth = 4;
constexpr std::uint32_t kQuest = 0x0015BD39;
constexpr Tick kLimit = 60 * kTickRate;

const PartyVote* last(const std::vector<PartyVote>& steps, VoteStep step) {
    for (auto it = steps.rbegin(); it != steps.rend(); ++it)
        if (it->step == step) return &*it;
    return nullptr;
}
}  // namespace

TEST_CASE("vote: asking opens a vote and the asker has said yes") {
    VoteBox box;
    const std::vector<PlayerId> two{kHostPlayer, kGuest};
    const auto steps = box.ask(kGuest, kQuest, 30, 100, two);
    REQUIRE(steps.size() == 1);
    CHECK((steps[0].step == VoteStep::Open));
    CHECK(steps[0].player == kGuest);
    CHECK(steps[0].id == 1);
    CHECK(steps[0].quest == kQuest);
    CHECK(steps[0].stage == 30);
    CHECK(steps[0].seconds == 60);
    CHECK(steps[0].yes == 1);
    CHECK(steps[0].no == 0);
    CHECK(box.ask(kHostPlayer, kQuest, 30, 110, two).empty());  // the same choice again: one vote
    const auto open = box.open(100 + 30 * kTickRate);
    REQUIRE(open);
    CHECK(open->seconds == 30);
}

TEST_CASE("vote: most votes win as soon as everyone has answered") {
    VoteBox box;
    const std::vector<PlayerId> three{kHostPlayer, kGuest, kThird};
    box.ask(kGuest, kQuest, 30, 0, three);
    auto steps = box.cast(kHostPlayer, 1, false, 10, three);
    REQUIRE(steps.size() == 1);
    CHECK((steps[0].step == VoteStep::Cast));
    CHECK(steps[0].yes == 1);
    CHECK(steps[0].no == 1);
    steps = box.cast(kThird, 1, true, 20, three);
    const auto* closed = last(steps, VoteStep::Closed);
    REQUIRE(closed);
    CHECK(closed->value == 1);
    CHECK_FALSE(closed->tie);
    CHECK(closed->yes == 2);
    CHECK(closed->no == 1);
    CHECK(box.carried(kQuest, 30));
    CHECK_FALSE(box.open(20));
}

TEST_CASE("vote: the host breaks a tie") {
    const std::vector<PlayerId> two{kHostPlayer, kGuest};
    {
        VoteBox box;  // guest asks (yes), host says no: 1-1, the host's no decides
        box.ask(kGuest, kQuest, 30, 0, two);
        const auto steps = box.cast(kHostPlayer, 1, false, 10, two);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 0);
        CHECK(closed->tie);
        CHECK_FALSE(box.carried(kQuest, 30));
    }
    {
        VoteBox box;  // host asks (yes), guest says no: 1-1, the host's yes decides
        box.ask(kHostPlayer, kQuest, 30, 0, two);
        const auto steps = box.cast(kGuest, 1, false, 10, two);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 1);
        CHECK(closed->tie);
    }
    {
        VoteBox box;  // four players, 2-2 with the host on the no side
        const std::vector<PlayerId> four{kHostPlayer, kGuest, kThird, kFourth};
        box.ask(kGuest, kQuest, 30, 0, four);
        box.cast(kThird, 1, true, 1, four);
        box.cast(kFourth, 1, false, 2, four);
        const auto steps = box.cast(kHostPlayer, 1, false, 3, four);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 0);
        CHECK(closed->tie);
    }
}

TEST_CASE("vote: no answer when the time is up is not counted") {
    VoteBox box;
    const std::vector<PlayerId> three{kHostPlayer, kGuest, kThird};
    box.ask(kGuest, kQuest, 30, 0, three);
    CHECK(box.update(kLimit - 1, three).empty());
    const auto steps = box.update(kLimit, three);
    const auto* closed = last(steps, VoteStep::Closed);
    REQUIRE(closed);
    CHECK(closed->value == 1);  // one yes, nobody else answered
    CHECK(closed->yes == 1);
    CHECK(closed->no == 0);
}

TEST_CASE("vote: a tie the host has not voted in is a no") {
    VoteBox box;
    const std::vector<PlayerId> three{kHostPlayer, kGuest, kThird};
    box.ask(kGuest, kQuest, 30, 0, three);
    box.cast(kThird, 1, false, 5, three);
    const auto steps = box.update(kLimit, three);
    const auto* closed = last(steps, VoteStep::Closed);
    REQUIRE(closed);
    CHECK(closed->value == 0);
    CHECK_FALSE(closed->tie);
}

TEST_CASE("vote: an answer can be changed until the vote closes") {
    VoteBox box;
    const std::vector<PlayerId> three{kHostPlayer, kGuest, kThird};
    box.ask(kGuest, kQuest, 30, 0, three);
    box.cast(kThird, 1, false, 5, three);
    auto steps = box.cast(kThird, 1, true, 6, three);
    REQUIRE(steps.size() == 1);
    CHECK(steps[0].yes == 2);
    CHECK(steps[0].no == 0);
    CHECK(box.cast(kThird, 7, true, 6, three).empty());   // not the open vote's number
    CHECK(box.cast(kFourth, 1, true, 6, three).empty());  // not in the session
}

TEST_CASE("vote: alone in the session there is nothing to wait for") {
    VoteBox box;
    const auto steps = box.ask(kHostPlayer, kQuest, 30, 0, {kHostPlayer});
    REQUIRE(steps.size() == 2);
    CHECK((steps[1].step == VoteStep::Closed));
    CHECK(steps[1].value == 1);
}

TEST_CASE("vote: what the party said yes to is answered yes at once, a no can be asked again") {
    VoteBox box;
    const std::vector<PlayerId> two{kHostPlayer, kGuest};
    box.ask(kGuest, kQuest, 30, 0, two);
    box.cast(kHostPlayer, 1, true, 1, two);
    auto steps = box.ask(kHostPlayer, kQuest, 30, 2, two);
    REQUIRE(steps.size() == 1);
    CHECK((steps[0].step == VoteStep::Closed));
    CHECK(steps[0].value == 1);
    CHECK(steps[0].id == 0);

    box.ask(kGuest, kQuest, 40, 10, two);
    box.cast(kHostPlayer, 2, false, 11, two);
    CHECK_FALSE(box.carried(kQuest, 40));
    steps = box.ask(kGuest, kQuest, 40, 12, two);
    REQUIRE(steps.size() == 1);
    CHECK((steps[0].step == VoteStep::Open));
    CHECK(steps[0].id == 3);
}

TEST_CASE("vote: one vote at a time, the next opens when this one closes") {
    VoteBox box;
    const std::vector<PlayerId> two{kHostPlayer, kGuest};
    box.ask(kGuest, kQuest, 30, 0, two);
    CHECK(box.ask(kHostPlayer, kQuest + 1, 100, 1, two).empty());
    CHECK(box.waiting() == 1);
    const auto steps = box.cast(kHostPlayer, 1, true, 2, two);
    REQUIRE(steps.size() == 3);  // the answer, the close, the next one opening
    CHECK((steps[1].step == VoteStep::Closed));
    CHECK((steps[2].step == VoteStep::Open));
    CHECK(steps[2].id == 2);
    CHECK(steps[2].player == kHostPlayer);
    CHECK(steps[2].quest == kQuest + 1);
}

TEST_CASE("vote: a player who leaves takes their vote along, the asker leaving ends the vote") {
    const std::vector<PlayerId> three{kHostPlayer, kGuest, kThird};
    const std::vector<PlayerId> hostAndGuest{kHostPlayer, kGuest};
    const std::vector<PlayerId> hostAndThird{kHostPlayer, kThird};
    {
        VoteBox box;  // the third player said no and left: guest yes + host yes carries it
        box.ask(kGuest, kQuest, 30, 0, three);
        box.cast(kThird, 1, false, 1, three);
        CHECK(box.left(kThird, 2, hostAndGuest).empty());
        const auto steps = box.cast(kHostPlayer, 1, true, 3, hostAndGuest);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 1);
        CHECK(closed->no == 0);
    }
    {
        VoteBox box;  // everyone left has answered once the silent one is gone
        box.ask(kGuest, kQuest, 30, 0, three);
        box.cast(kHostPlayer, 1, true, 1, three);
        const auto steps = box.left(kThird, 2, hostAndGuest);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 1);
    }
    {
        VoteBox box;
        box.ask(kGuest, kQuest, 30, 0, three);
        const auto steps = box.left(kGuest, 2, hostAndThird);
        const auto* closed = last(steps, VoteStep::Closed);
        REQUIRE(closed);
        CHECK(closed->value == 0);
        CHECK_FALSE(box.carried(kQuest, 30));
    }
}
