#pragma once
// Smooths remote actors: keeps recent snapshots and samples them a little in the
// past (interpolation), or a little ahead when packets are late (extrapolation).
#include <deque>
#include <optional>

#include "wp/types.h"

namespace wp {

class SnapshotBuffer {
public:
    explicit SnapshotBuffer(std::size_t capacity = 32) : capacity_(capacity) {}

    // Out-of-order or duplicate snapshots (tick <= newest) are dropped.
    void push(const ActorState& s);

    // State at fractional `tick`. Between two snapshots: lerp. After the newest:
    // extrapolate with its velocity, at most `maxExtrapolateTicks`, then hold.
    std::optional<ActorState> sample(double tick, double maxExtrapolateTicks = 6.0) const;

    std::size_t size() const { return buf_.size(); }
    std::optional<Tick> newestTick() const;

private:
    std::deque<ActorState> buf_;
    std::size_t capacity_;
};

// Shortest-path angle blend for yaw in radians.
float lerpAngle(float a, float b, float t);

}  // namespace wp
