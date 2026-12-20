#include "wp/interpolation.h"

#include <algorithm>
#include <atomic>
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

namespace {

float dist(Vec3 a, Vec3 b) {
    const Vec3 d = a - b;
    return std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
}

std::atomic<double> gDelayMin{2.0}, gDelayPerJitter{2.0}, gDelayMax{20.0};

bool isJump(const ActorState& a, const ActorState& b) {
    return (b.flags & ActorFlags::kTeleported) || dist(a.pos, b.pos) > SnapshotBuffer::kSnapDistance;
}

}  // namespace

void SnapshotBuffer::setDelay(double minTicks, double perJitter, double maxTicks) {
    minTicks = std::clamp(minTicks, 0.0, 60.0);
    gDelayMin = minTicks;
    gDelayPerJitter = std::clamp(perJitter, 0.0, 10.0);
    gDelayMax = std::clamp(maxTicks, minTicks, 120.0);
}

bool SnapshotBuffer::push(const ActorState& s, double arrivalTick) {
    if (!buf_.empty() && s.tick <= buf_.back().tick) return false;
    if (arrivalTick >= 0) {
        const double sample = arrivalTick - static_cast<double>(s.tick);
        if (!haveOffset_) {
            offset_ = sample;
            haveOffset_ = true;
        } else {
            const double dev = sample - offset_;
            // Track the offset slowly; take the earliest arrivals as the baseline so a
            // burst of late packets reads as jitter, not as a clock change.
            offset_ += (dev < 0 ? 0.5 : 0.02) * dev;
            jitter_ += 0.1 * (std::fabs(dev) - jitter_);
        }
    }
    buf_.push_back(s);
    while (buf_.size() > capacity_) buf_.pop_front();
    return true;
}

double SnapshotBuffer::renderDelay() const {
    const double lo = gDelayMin.load(), hi = gDelayMax.load();
    return std::clamp(lo + gDelayPerJitter.load() * jitter_, lo, hi);
}

std::optional<double> SnapshotBuffer::playbackTick(double nowTick) const {
    if (buf_.empty()) return std::nullopt;
    const double senderNow = haveOffset_ ? nowTick - offset_ : static_cast<double>(buf_.back().tick);
    return senderNow - renderDelay();
}

std::optional<ActorState> SnapshotBuffer::sampleNow(double nowTick) const {
    const auto at = playbackTick(nowTick);
    if (!at) return std::nullopt;
    return sample(*at);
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

    auto hi = std::upper_bound(buf_.begin(), buf_.end(), tick,
                               [](double t, const ActorState& s) { return t < s.tick; });
    const ActorState& b = *hi;
    const ActorState& a = *(hi - 1);
    if (isJump(a, b)) return a;  // hold until the jump's tick, then snap (next interval starts at b)

    const float t = static_cast<float>((tick - a.tick) / static_cast<double>(b.tick - a.tick));
    ActorState out = b;
    out.tick = static_cast<Tick>(tick);
    out.pos = a.pos + (b.pos - a.pos) * t;
    out.vel = a.vel + (b.vel - a.vel) * t;
    out.yaw = lerpAngle(a.yaw, b.yaw, t);
    out.health = a.health + (b.health - a.health) * t;
    const int n = std::min(a.animCount, b.animCount);
    for (int i = 0; i < n; ++i) {
        // Whole numbers (state ids) are never blended: halfway between state 3 and
        // state 7 is not state 5. They switch at the midpoint like the other flags.
        const bool stepped = (((a.animStepped | b.animStepped) >> i) & 1u) != 0;
        out.anim[i] = stepped ? (t < 0.5f ? a.anim[i] : b.anim[i]) : a.anim[i] + (b.anim[i] - a.anim[i]) * t;
    }
    // Discrete fields switch at the midpoint.
    if (t < 0.5f) {
        out.locomotion = a.locomotion;
        out.flags = a.flags;
        out.animBools = a.animBools;
        out.furniture = a.furniture;
        out.furnitureBase = a.furnitureBase;
    }
    return out;
}

}  // namespace wp
