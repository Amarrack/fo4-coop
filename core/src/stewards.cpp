#include "wp/stewards.h"

#include <algorithm>
#include <numeric>

namespace wp::stewards {

PlayerId stewardOf(const std::vector<Steward>& who, PlayerId player) {
    for (const auto& s : who)
        if (s.player == player) return s.steward;
    return kHostPlayer;
}

std::vector<Steward> elect(const std::vector<Where>& players, const std::vector<Steward>& before, const Rules& rules) {
    const std::size_t n = players.size();
    std::vector<std::size_t> group(n);
    std::iota(group.begin(), group.end(), std::size_t{0});
    const auto root = [&](std::size_t i) {
        while (group[i] != i) i = group[i] = group[group[i]];
        return i;
    };
    const auto wasWith = [&](PlayerId a, PlayerId b) {
        bool haveA = false, haveB = false;
        PlayerId sa = kHostPlayer, sb = kHostPlayer;
        for (const auto& s : before) {
            if (s.player == a) haveA = true, sa = s.steward;
            if (s.player == b) haveB = true, sb = s.steward;
        }
        return haveA && haveB && sa == sb;
    };
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t j = i + 1; j < n; ++j) {
            const auto& a = players[i];
            const auto& b = players[j];
            if (!a.area || a.area != b.area || !a.hasPos || !b.hasPos) continue;
            const Vec3 d = a.pos - b.pos;
            const float dist2 = d.x * d.x + d.y * d.y + d.z * d.z;
            const float limit = wasWith(a.player, b.player) ? rules.splitUnits : rules.joinUnits;
            if (dist2 <= limit * limit) group[root(i)] = root(j);
        }
    }
    std::vector<Steward> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        PlayerId lowest = players[i].player;
        bool withHost = false;
        for (std::size_t j = 0; j < n; ++j) {
            if (root(j) != root(i)) continue;
            lowest = (std::min)(lowest, players[j].player);
            if (players[j].player == rules.host) withHost = true;
        }
        if (withHost) lowest = rules.host;   // the host's game runs the world wherever the host is
        out.push_back({players[i].player, lowest});
    }
    std::sort(out.begin(), out.end(), [](const Steward& a, const Steward& b) { return a.player < b.player; });
    return out;
}

}  // namespace wp::stewards
