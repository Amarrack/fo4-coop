#pragma once
// Games that drifted apart, noticed and put right without a reload.
//
// Everything that is shared is told once, when it happens: a door opens, an enemy dies, a
// barrel blows up. If that one telling goes wrong in one game (the thing was not loaded
// there, the game refused the call, two changes crossed on the way), the games disagree
// from then on, and nothing ever looks again: the enemy stays alive on one screen and dead
// on the other until someone reloads.
//
// So every few seconds each guest's game tells the host how a handful of things around its
// character stand (StateCheck in wp/messages.h), and the host compares. The host's game is
// the truth. This file is the comparing: the Referee keeps, per guest, what stood
// differently and since when.
//
//  - A difference seen once is only watched: the change may still be on its way (a door
//    that is swinging, a kill shot that is crossing the wire).
//  - The same difference seen again after `confirm` is put right: the host answers with how
//    it stands there (StateFix) and the guest's game does the same to its own.
//  - What still differs after that is told again, with more time in between, `maxFixes`
//    times in all. After that it is given up and logged once: something in that game
//    refuses the change, and telling it forever would only fill the log.
//  - Some things only go one way: nothing un-explodes, a quest does not go back a stage, an
//    item a guest still sees is switched off but one it lacks is not made anew. A guest that
//    is "ahead" in that sense is counted and left alone.
//
// Game-agnostic: ids and values are numbers, time is session ticks.
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "wp/messages.h"
#include "wp/types.h"

namespace wp::drift {

// Which way a kind of thing can be put right.
enum class Rule {
    Exact,     // made the same as the host's, whichever way it differs
    OnlyUp,    // only raised to the host's value
    OnlyDown,  // only lowered to the host's value
};
Rule ruleOf(StateKind kind);
// The guest's game needs putting right, and can be.
bool fixable(StateKind kind, std::uint16_t guest, std::uint16_t host);
// What a kind is called in the log ("door", "lock"...), and one of its values ("open").
const char* nameOf(StateKind kind);
const char* valueName(StateKind kind, std::uint16_t value);

struct Limits {
    Tick        confirm = kTickRate * 2;   // a difference must stand this long before it is put right
    int         maxFixes = 3;              // told this often, then given up
    std::size_t maxSuspects = 4096;
};

enum class Verdict {
    Same,      // the games agree (or agree again)
    Settled,   // they agree again after we told the guest to put it right: it worked
    Unknown,   // the host does not know how it stands: nothing to compare with
    Watching,  // differs, not long enough yet
    Fix,       // differs for long enough: tell the guest now
    Ahead,     // differs the way that can't be put right; said once per thing
    GaveUp,    // told maxFixes times and it still differs; said once per thing
    Stuck,     // the same, every time after that once
};

struct Stats {
    std::uint64_t checked = 0, unknown = 0, differed = 0, fixes = 0, settled = 0, ahead = 0, gaveUp = 0;
};

// One per guest.
class Referee {
public:
    explicit Referee(Limits limits = {}) : limits_(limits) {}
    // One thing of a guest's check: how it stands there and, if known, in the host's game.
    Verdict judge(const StateEntry& guest, std::optional<std::uint16_t> host, Tick now);
    // How many times the guest was told about this thing so far.
    int         fixesOf(StateKind kind, std::uint32_t ref) const;
    std::size_t suspects() const { return suspects_.size(); }

private:
    struct Suspect {
        std::uint16_t guest = 0, host = 0;
        Tick          since = 0;
        int           fixes = 0;
        bool          ahead = false, gaveUp = false;
    };
    static std::uint64_t key(StateKind kind, std::uint32_t ref) {
        return (static_cast<std::uint64_t>(kind) << 32) | ref;
    }
    Limits                                     limits_;
    std::unordered_map<std::uint64_t, Suspect> suspects_;
};

}  // namespace wp::drift
