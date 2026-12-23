#include "wp/trade.h"

#include <algorithm>

namespace wp {
namespace {

Trade cancelFor(PlayerId from, PlayerId to) {
    Trade c;
    c.from = from;
    c.to = to;
    c.step = TradeStep::Cancel;
    return c;
}

// Only what can change hands: a record, a count above zero, within the limits.
std::vector<ContainerItem> tidy(const std::vector<ContainerItem>& in) {
    std::vector<ContainerItem> out;
    for (const auto& it : in) {
        if (!it.item || it.count <= 0 || it.mods.size() > kMaxModsPerItem) continue;
        if (out.size() >= kMaxTradeItems) break;
        out.push_back(it);
    }
    return out;
}

}  // namespace

const TradeDesk::Deal* TradeDesk::find(PlayerId id) const {
    for (const auto& d : deals_)
        if (d.a.id == id || d.b.id == id) return &d;
    return nullptr;
}

TradeDesk::Deal* TradeDesk::find(PlayerId id) {
    return const_cast<Deal*>(static_cast<const TradeDesk*>(this)->find(id));
}

void TradeDesk::erase(PlayerId id) {
    deals_.erase(std::remove_if(deals_.begin(), deals_.end(), [id](const Deal& d) { return d.a.id == id || d.b.id == id; }),
                 deals_.end());
}

std::vector<TradeDesk::Out> TradeDesk::step(Trade t) {
    std::vector<Out> out;
    if (t.from == kNoPlayer || !validTradeStep(t.step) || t.step == TradeStep::Done) return out;
    Deal* deal = find(t.from);
    // The other player of the sender's trade; the message's own `to` is not trusted.
    const PlayerId other = deal ? (deal->a.id == t.from ? deal->b.id : deal->a.id) : kNoPlayer;

    if (t.step == TradeStep::Ask) {
        if (t.to == kNoPlayer || t.to == t.from) return out;
        if (deal) {
            // Both asked each other: that is a yes.
            if (!deal->agreed && deal->b.id == t.from && deal->a.id == t.to) {
                deal->agreed = true;
                Trade yes;
                yes.from = t.from;
                yes.to = t.to;
                yes.step = TradeStep::Agree;
                out.push_back({t.to, yes});
                yes.from = t.to;
                yes.to = t.from;
                out.push_back({t.from, yes});
            } else if (other != t.to) {
                out.push_back({t.from, cancelFor(t.to, t.from)});  // one trade at a time
            }
            return out;
        }
        if (find(t.to)) {
            out.push_back({t.from, cancelFor(t.to, t.from)});      // the other one is busy
            return out;
        }
        Deal d;
        d.a.id = t.from;
        d.b.id = t.to;
        deals_.push_back(d);
        Trade ask;
        ask.from = t.from;
        ask.to = t.to;
        ask.step = TradeStep::Ask;
        out.push_back({t.to, ask});
        return out;
    }

    if (!deal) {
        // Nothing open (it was cancelled a moment ago): the sender's window closes.
        if (t.step != TradeStep::Cancel && t.to != kNoPlayer) out.push_back({t.from, cancelFor(t.to, t.from)});
        return out;
    }
    Side& mine = deal->a.id == t.from ? deal->a : deal->b;
    Side& theirs = deal->a.id == t.from ? deal->b : deal->a;
    t.to = other;
    t.gives.clear();

    switch (t.step) {
        case TradeStep::Agree:
            if (deal->agreed || deal->b.id != t.from) return out;  // only the one asked can say yes
            deal->agreed = true;
            t.items.clear();
            out.push_back({other, t});
            break;
        case TradeStep::Offer:
            if (!deal->agreed || t.revision <= mine.revision) return out;
            mine.revision = t.revision;
            mine.offer = tidy(t.items);
            mine.ready = theirs.ready = false;
            t.items = mine.offer;
            out.push_back({other, t});
            break;
        case TradeStep::Ready:
            if (!deal->agreed || t.revision != mine.revision || t.seen != theirs.revision) return out;
            mine.ready = true;
            t.items.clear();
            out.push_back({other, t});
            if (mine.ready && theirs.ready) {
                Trade done;
                done.step = TradeStep::Done;
                done.from = theirs.id;
                done.to = mine.id;
                done.items = theirs.offer;
                done.gives = mine.offer;
                done.revision = mine.revision;
                done.seen = theirs.revision;
                out.push_back({mine.id, done});
                done.from = mine.id;
                done.to = theirs.id;
                done.items = mine.offer;
                done.gives = theirs.offer;
                done.revision = theirs.revision;
                done.seen = mine.revision;
                out.push_back({theirs.id, done});
                erase(t.from);
            }
            break;
        case TradeStep::NotReady:
            if (!mine.ready) return out;
            mine.ready = false;
            t.items.clear();
            out.push_back({other, t});
            break;
        case TradeStep::Cancel:
            t.items.clear();
            out.push_back({other, t});
            erase(t.from);
            break;
        default: break;
    }
    return out;
}

std::vector<TradeDesk::Out> TradeDesk::playerLeft(PlayerId id) {
    std::vector<Out> out;
    if (const Deal* d = find(id)) {
        const PlayerId other = d->a.id == id ? d->b.id : d->a.id;
        out.push_back({other, cancelFor(id, other)});
        erase(id);
    }
    return out;
}

}  // namespace wp
