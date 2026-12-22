#pragma once
// A living actor thrown into the sky by the game's physics, and held on the ground instead.
//
// Dec 22 test, Concord: the Deathclaw walked over two raiders it had just killed. In the
// host's game the bodies and their guns were thrown about and the Deathclaw shot 36 m
// straight up in under a second (z 6196 -> 8713), fell back and died of the fall. Nothing
// of ours had touched it: no script moved it and no explosion went off. The host's game
// decides for everyone, so the whole party lost the fight to a physics accident.
//
// The host reads every actor it sends many times a second. This watches those reads for
// one thing: an actor that is neither sitting nor dead and climbs faster than anything in
// the game climbs by itself, for several reads in a row. From then on it is put back where
// it last stood calmly, at every read, until it stops rising. An actor held near the ground
// has no height to fall from.
//
// Game-agnostic: positions are game units (70 to a meter), time is seconds.
#include "wp/types.h"

namespace wp::fling {

struct Limits {
    float upSpeed = 1500.f;     // units a second upwards: a jump leaves the ground at about 400
    float rise = 150.f;         // and this far above where it last stood calmly
    int   confirm = 2;          // that many reads in a row (one alone can be a hitch)
    float calmSpeed = 300.f;    // up or down, below this it stands, walks or climbs stairs
    float calmMaxAge = 3.f;     // seconds: a calm place older than this is no place to go back to
    float teleport = 1500.f;    // one read's step beyond this: a script moved it, not physics
    float minDt = 0.004f;       // reads closer together than this say nothing about speed
    float maxDt = 0.1f;         // and reads further apart neither
    float slack = 30.f;         // held: put back once it is this far above its calm place
    float settle = 0.4f;        // held: let go after it did not rise for this long
    float maxHold = 5.f;        // held: never longer than this
    float cooldown = 2.f;       // after giving up: left alone this long
};

enum class Action {
    None,      // nothing to do
    Caught,    // thrown just now: put it at `putAt`
    Hold,      // still held; `put` says whether it must be put at `putAt` again
    Released,  // it stopped rising: left to the game again
    GaveUp,    // held for maxHold and still rising: left to the game again
};

struct Result {
    Action action = Action::None;
    bool   put = false;
    Vec3   putAt;
    float  upSpeed = 0.f;  // units a second, as measured at this read
    float  rise = 0.f;     // units above its calm place at this read
};

// One actor's watch. step() once per read of its position.
class Watch {
public:
    explicit Watch(Limits limits = {}) : lim_(limits) {}

    // `pos` as the game has it now, `dt` seconds since the last read, `eligible`: alive, not
    // in furniture, not riding anything. A read that is not eligible forgets everything.
    Result step(const Vec3& pos, float dt, bool eligible) {
        Result r;
        if (!eligible) {
            const bool was = holding_;
            reset();
            if (was) r.action = Action::Released;
            return r;
        }
        if (!haveLast_ || dt < lim_.minDt) {
            if (!haveLast_) {
                last_ = pos;
                haveLast_ = true;
            }
            return holding_ ? held(r) : r;
        }
        const Vec3  step = pos - last_;
        const float vz = step.z / dt;
        const float moved2 = step.x * step.x + step.y * step.y + step.z * step.z;
        last_ = pos;
        if (cooldown_ > 0.f) cooldown_ -= dt;
        if (holding_) {
            heldFor_ += dt;
            r.upSpeed = vz;
            r.rise = pos.z - calm_.z;
            // A long gap between reads (a hitch) says nothing either way.
            if (dt <= lim_.maxDt) quiet_ = vz < lim_.calmSpeed ? quiet_ + dt : 0.f;
            if (quiet_ >= lim_.settle && r.rise <= lim_.slack) {
                holding_ = false;
                setCalm(pos);
                r.action = Action::Released;
                return r;
            }
            if (heldFor_ >= lim_.maxHold) {
                holding_ = false;
                haveCalm_ = false;
                cooldown_ = lim_.cooldown;
                r.action = Action::GaveUp;
                return r;
            }
            if (r.rise > lim_.slack) {
                r.put = true;
                r.putAt = calm_;
                last_ = calm_;  // the next read measures from where we put it
            }
            r.action = Action::Hold;
            return r;
        }
        if (dt > lim_.maxDt || moved2 > lim_.teleport * lim_.teleport) {
            // A hitch or a move by script: start over from here.
            fast_ = 0;
            haveCalm_ = false;
            return r;
        }
        if (vz > -lim_.calmSpeed && vz < lim_.calmSpeed) {
            setCalm(pos);
            fast_ = 0;
            return r;
        }
        calmAge_ += dt;
        fast_ = vz > lim_.upSpeed ? fast_ + 1 : 0;
        if (fast_ >= lim_.confirm && haveCalm_ && calmAge_ <= lim_.calmMaxAge && pos.z - calm_.z >= lim_.rise &&
            cooldown_ <= 0.f) {
            holding_ = true;
            heldFor_ = quiet_ = 0.f;
            fast_ = 0;
            r.action = Action::Caught;
            r.put = true;
            r.putAt = calm_;
            r.upSpeed = vz;
            r.rise = pos.z - calm_.z;
            last_ = calm_;
        }
        return r;
    }

    bool holding() const { return holding_; }
    void reset() { *this = Watch(lim_); }

private:
    Result held(Result r) const {
        r.action = Action::Hold;
        return r;
    }
    void setCalm(const Vec3& pos) {
        calm_ = pos;
        calmAge_ = 0.f;
        haveCalm_ = true;
    }

    Limits lim_;
    Vec3   last_, calm_;
    bool   haveLast_ = false, haveCalm_ = false, holding_ = false;
    int    fast_ = 0;
    float  calmAge_ = 0.f, heldFor_ = 0.f, quiet_ = 0.f, cooldown_ = 0.f;
};

}  // namespace wp::fling
