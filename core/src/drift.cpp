#include "wp/drift.h"

namespace wp::drift {

Rule ruleOf(StateKind kind) {
    switch (kind) {
        case StateKind::Destruction:
        case StateKind::QuestStage:
        case StateKind::QuestDone: return Rule::OnlyUp;
        case StateKind::Item: return Rule::OnlyDown;
        default: return Rule::Exact;
    }
}

bool fixable(StateKind kind, std::uint16_t guest, std::uint16_t host) {
    switch (ruleOf(kind)) {
        case Rule::OnlyUp: return host > guest;
        case Rule::OnlyDown: return host < guest;
        default: return host != guest;
    }
}

const char* nameOf(StateKind kind) {
    switch (kind) {
        case StateKind::Door: return "door or lid";
        case StateKind::Lock: return "lock";
        case StateKind::Destruction: return "breakable thing";
        case StateKind::Item: return "item";
        case StateKind::Actor: return "actor";
        case StateKind::QuestStage: return "quest";
        case StateKind::QuestDone: return "quest";
    }
    return "thing";
}

const char* valueName(StateKind kind, std::uint16_t value) {
    switch (kind) {
        case StateKind::Door: return value ? "open" : "closed";
        case StateKind::Lock: return value ? "locked" : "unlocked";
        case StateKind::Item: return value ? "lying there" : "gone";
        case StateKind::Actor: return value ? "alive" : "dead";
        case StateKind::QuestDone: return value ? "completed" : "not completed";
        default: return nullptr;  // a number: a stage
    }
}

Verdict Referee::judge(const StateEntry& guest, std::optional<std::uint16_t> host, Tick now) {
    const auto k = key(guest.kind, guest.ref);
    if (!host) return Verdict::Unknown;
    const auto it = suspects_.find(k);
    if (*host == guest.value) {
        if (it == suspects_.end()) return Verdict::Same;
        const bool told = it->second.fixes > 0;
        suspects_.erase(it);
        return told ? Verdict::Settled : Verdict::Same;
    }
    if (it == suspects_.end() && suspects_.size() >= limits_.maxSuspects) suspects_.clear();
    auto [at, fresh] = suspects_.try_emplace(k);
    auto& s = at->second;
    const bool changed = fresh || s.guest != guest.value || s.host != *host;
    s.guest = guest.value;
    s.host = *host;
    if (!fixable(guest.kind, guest.value, *host)) {
        const bool said = s.ahead;
        s.ahead = true;
        s.since = now;
        return said ? Verdict::Stuck : Verdict::Ahead;
    }
    if (s.ahead) {  // it differs the other way round now: a new matter
        s.ahead = false;
        s.since = now;
        return Verdict::Watching;
    }
    if (s.gaveUp) return Verdict::Stuck;
    if (changed) {
        // Still moving (a stage further, the other way round): the clock starts again.
        s.since = now;
        return Verdict::Watching;
    }
    // Each telling gets more time to take hold than the one before.
    const Tick wait = limits_.confirm * static_cast<Tick>(1 + 2 * s.fixes);
    if (now - s.since < wait) return Verdict::Watching;
    if (s.fixes >= limits_.maxFixes) {
        s.gaveUp = true;
        return Verdict::GaveUp;
    }
    ++s.fixes;
    s.since = now;
    return Verdict::Fix;
}

int Referee::fixesOf(StateKind kind, std::uint32_t ref) const {
    const auto it = suspects_.find(key(kind, ref));
    return it == suspects_.end() ? 0 : it->second.fixes;
}

}  // namespace wp::drift
