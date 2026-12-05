#include "fall_detector.h"
#include <cassert>
#include <cstring>
#include <cmath>
#include <cstdio>

struct Trial {
    FallDetector d;
    int64_t us = 0;
    void feed(int frames, FallVector a = {0,0,1}, float turn = 0) {
        while (frames-- > 0) {
            us += 20000;
            d.Update(us, a, {turn,0,0});
        }
    }
    void check(FallState state, const char* source) {
        assert(d.state() == state && std::strcmp(d.baseline_source,source) == 0);
    }
};

int main() {
    Trial t;
    t.feed(55);
    t.feed(1,{0,0,1},200);
    t.check(FallState::Candidate,"一秒快照");
    t.feed(35);
    assert(t.d.state() == FallState::Reset);
    t.feed(110);
    assert(t.d.state() == FallState::Daily);
    t.feed(1,{2,0,0},200);
    t.check(FallState::Candidate,"一秒快照");
    assert(t.d.newest_age_ms <= 100 && t.d.snapshot_count > 1);
    t.feed(35);
    assert(t.d.state() == FallState::Observe);
    t.feed(90,{1,0,0});
    assert(t.d.state() == FallState::Pending && std::fabs(t.d.angle_deg-90) < .1);
    t.d.Reset(t.us,"acknowledged");
    t.feed(110,{0,0,1},50);
    t.feed(1,{0,0,1},200);
    t.check(FallState::Candidate,"平稳时间不足");

    Trial moving;
    moving.feed(120,{0,0,1},55);
    moving.feed(1,{0,0,1},200);
    moving.check(FallState::Candidate,"平稳时间不足");
    moving.feed(35);
    assert(moving.d.state() == FallState::Reset && moving.d.angle_deg < 0);

    Trial gap;
    gap.feed(55);
    gap.us += 100000;
    gap.feed(1);
    assert(gap.d.state() == FallState::Reset);
    gap.feed(110,{0,0,1},55);
    gap.feed(1,{0,0,1},200);
    gap.check(FallState::Candidate,"采样缺口后重建");

    Trial preserve;
    preserve.feed(55);
    preserve.feed(1,{0,0,1},200);
    preserve.feed(35);
    preserve.feed(110,{0,0,1},55);
    preserve.feed(1,{0,0,1},200);
    preserve.check(FallState::Candidate,"八秒内最近估计");
    puts("PASS: cooldown learning, isolated turn retention, 90-degree observation, acknowledgement, missing baseline and gap");
}
