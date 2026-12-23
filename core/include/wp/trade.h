#pragma once
// The host's table of open trades between players.
//
// Two players trade through a window: each puts items on the table, both press ready,
// and the items change hands. Every step of it (Trade in messages.h) goes through the
// host, and this table decides what counts:
//  - a player is in one trade at a time; asking a busy player is answered with Cancel;
//  - two players asking each other at the same moment have agreed;
//  - an offer that changes takes back both players' "ready", so nobody can swap the
//    goods after the other has accepted;
//  - "ready" only counts when it names the newest offer of both sides, so a "ready"
//    that crossed a changed offer on the wire is dropped;
//  - with both ready the table says Done to both, each with what it gets and gives.
// No game code here: the plugin moves the items when it hears Done.
#include <cstddef>
#include <vector>

#include "wp/messages.h"

namespace wp {

class TradeDesk {
public:
    struct Out {
        PlayerId to = kNoPlayer;  // who gets it
        Trade    msg;
    };
    // One player's step (`t.from` is who really sent it). What to deliver, and to whom.
    std::vector<Out> step(Trade t);
    // A player left the session: its trade is cancelled for the other one.
    std::vector<Out> playerLeft(PlayerId id);
    bool             busy(PlayerId id) const { return find(id) != nullptr; }
    std::size_t      open() const { return deals_.size(); }

private:
    struct Side {
        PlayerId                   id = kNoPlayer;
        std::uint16_t              revision = 0;
        bool                       ready = false;
        std::vector<ContainerItem> offer;
    };
    struct Deal {
        Side a, b;            // a asked b
        bool agreed = false;
    };
    const Deal* find(PlayerId id) const;
    Deal*       find(PlayerId id);
    void        erase(PlayerId id);
    std::vector<Deal> deals_;
};

}  // namespace wp
