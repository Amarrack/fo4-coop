#pragma once
// Smooths remote actors: keeps recent snapshots and samples them a little in the
// past (interpolation), or a little ahead when packets are late (extrapolation).
// The delay adapts to measured network jitter: steady connections get ~2 ticks
// (33 ms at 60 ticks a second), jittery ones more, so motion stays smooth either way.
#include <deque>
#include <optional>

#include "wp/types.h"

namespace wp {

class SnapshotBuffer {
public:
    explicit SnapshotBuffer(std::size_t capacity = 32) : capacity_(capacity) {}

    // `arrivalTick` is the receiver's clock when the packet arrived (for jitter).
    // Out-of-order or duplicate snapshots (tick <= newest) are dropped.
    // Returns whether the snapshot was new (kept).
    bool push(const ActorState& s, double arrivalTick = -1.0);

    // State at fractional `tick`. Between two snapshots: blend. After the newest:
    // extrapolate with its velocity, at most `maxExtrapolateTicks`, then hold.
    // A snapshot flagged kTeleported, or one that jumped farther than kSnapDistance,
    // is never blended with the one before it.
    std::optional<ActorState> sample(double tick, double maxExtrapolateTicks = 12.0) const;

    // Sample at the receiver's `nowTick`, delayed by the adaptive render delay and
    // corrected for the clock offset between sender and receiver.
    std::optional<ActorState> sampleNow(double nowTick) const;
    // The sender's tick that sampleNow(nowTick) shows; nullopt while empty.
    std::optional<double> playbackTick(double nowTick) const;

    double renderDelay() const;            // ticks
    // The playback delay of every buffer in this process: at least `minTicks`, plus
    // `perJitter` times the measured jitter, at most `maxTicks`. The default (2, 2, 20)
    // is 33 ms on a steady link at 60 ticks a second.
    static void setDelay(double minTicks, double perJitter, double maxTicks);
    double jitter() const { return jitter_; }
    std::size_t size() const { return buf_.size(); }
    std::optional<Tick> newestTick() const;

    static constexpr float kSnapDistance = 1500.0f;  // game units (~21 m) in one snapshot

private:
    std::deque<ActorState> buf_;
    std::size_t capacity_;
    // Receiver clock minus sender clock, smoothed. Lets sampleNow map local time
    // onto the sender's ticks without synchronized clocks.
    double offset_ = 0.0;
    bool   haveOffset_ = false;
    double jitter_ = 0.0;                 // ticks, smoothed absolute deviation
};

// Shortest-path angle blend for yaw in radians.
float lerpAngle(float a, float b, float t);

}  // namespace wp
