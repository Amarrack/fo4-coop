#include "wp/interpolation.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace wp {

float lerpAngle(float a, float b, float t) {
    constexpr float twoPi = 2.0f * std::numbers::pi_v<float>;
    float d = std::fmod(b - a, twoPi);
    if (d > std::numbers::pi_v<float>) d -= twoPi;
    if (d < -std::numbers::pi_v<float>) d += twoPi;
    float r = std::fmod(a + d * t, twoPi);
    if (r < 0) r += twoPi;
    return r;
}

void SnapshotBuffer::push(const ActorState& s) {
    if (!buf_.empty() && s.tick <= buf_.back().tick) return;
    buf_.push_back(s);
    while (buf_.size() > capacity_) buf_.pop_front();
}

std::optional<Tick> SnapshotBuffer::newestTick() const {
    if (buf_.empty()) return std::nullopt;
    return buf_.back().tick;
}

std::optional<ActorState> SnapshotBuffer::sample(double tick, double maxExtrapolateTicks) const {
    if (buf_.empty()) return std::nullopt;
    if (tick <= buf_.front().tick) return buf_.front();

    const ActorState& newest = buf_.back();
    if (tick >= newest.tick) {
        const double ahead = std::min(tick - newest.tick, maxExtrapolateTicks);
        ActorState out = newest;
        out.pos = newest.pos + newest.vel * static_cast<float>(ahead / kTickRate);
        return out;
    }

    // Find the pair around `tick`.
    auto hi = std::upper_bound(buf_.begin(), buf_.end(), tick,
                               [](double t, const ActorState& s) { return t < s.tick; });
    const ActorState& b = *hi;
    const ActorState& a = *(hi - 1);
    const float t = static_cast<float>((tick - a.tick) / static_cast<double>(b.tick - a.tick));

    ActorState out = b;
    out.tick = static_cast<Tick>(tick);
    out.pos = a.pos + (b.pos - a.pos) * t;
    out.vel = a.vel + (b.vel - a.vel) * t;
    out.yaw = lerpAngle(a.yaw, b.yaw, t);
    out.health = a.health + (b.health - a.health) * t;
    // Discrete fields (anim, flags) switch at the midpoint.
    if (t < 0.5f) {
        out.anim = a.anim;
        out.flags = a.flags;
    }
    return out;
}

}  // namespace wp
