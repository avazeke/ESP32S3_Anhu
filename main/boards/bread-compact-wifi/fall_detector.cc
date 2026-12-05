#include "fall_detector.h"
#include <algorithm>
#include <cmath>

namespace {
float dot(FallVector a, FallVector b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
float norm(FallVector v) { return std::sqrt(dot(v,v)); }
}
const char* FallStateName(FallState state) {
    switch (state) {
    case FallState::Daily: return "daily";
    case FallState::Candidate: return "candidate";
    case FallState::Observe: return "observe";
    case FallState::Pending: return "pending";
    case FallState::Reset: return "reset";
    }
    return "unknown";
}

void FallDetector::Reset(int64_t us, const char* why) {
    ClearHistory();
    rebuilding_after_gap_ = false;
    FinishEvent(us, why);
}

void FallDetector::FinishEvent(int64_t us, const char* why) {
    state_ = FallState::Reset;
    reason = why;
    entered_ = us;
    stable_start_ = -1;
}

void FallDetector::ClearHistory() {
    baseline_time_ = stable_start_ = -1;
    for (auto& point : history_) point.us = -1;
}

bool FallDetector::StableGravity(int64_t us, FallVector a, bool quiet, FallVector& mean) {
    if (!quiet) {
        stable_start_ = -1;
        return false;
    }
    if (stable_start_ < 0 ||
        norm({a.x-anchor_.x, a.y-anchor_.y, a.z-anchor_.z}) > cfg_.gravity_spread_g) {
        stable_start_ = us;
        anchor_ = a;
        filtered_ = a;
    } else {
        float dt_ms = (us - filter_time_) / 1000.f;
        float alpha = dt_ms / (cfg_.filter_ms + dt_ms);
        filtered_.x += alpha * (a.x - filtered_.x);
        filtered_.y += alpha * (a.y - filtered_.y);
        filtered_.z += alpha * (a.z - filtered_.z);
    }
    filter_time_ = us;
    if (us - stable_start_ < cfg_.stable_ms * 1000LL) return false;
    mean = filtered_;
    anchor_ = filtered_;
    return true;
}

void FallDetector::Update(int64_t us, FallVector a, FallVector g) {
    accel_g = norm(a);
    gyro_dps = norm(g);
    bool gap = previous_ >= 0 && (us <= previous_ || us - previous_ > cfg_.max_gap_ms * 1000LL);
    previous_ = us;
    if (gap) {
        ClearHistory();
        rebuilding_after_gap_ = true;
        if (state_ != FallState::Pending) FinishEvent(us, "sample gap; discarded evidence");
        return;
    }
    if (state_ == FallState::Pending) return;
    const int64_t age = us - entered_;
    const bool quiet = std::fabs(accel_g - 1) <= cfg_.gravity_error_g && gyro_dps <= cfg_.quiet_dps;
    FallVector gravity{};
    if (state_ == FallState::Daily || state_ == FallState::Reset) {
        if (StableGravity(us, a, quiet, gravity) &&
            (baseline_time_ < 0 || us - baseline_time_ >= cfg_.baseline_step_ms * 1000LL)) {
            history_[next_] = {us, gravity};
            last_stable_ = gravity;
            next_ = (next_ + 1) % (sizeof(history_) / sizeof(history_[0]));
            baseline_time_ = us;
            rebuilding_after_gap_ = false;
        }
        if (state_ == FallState::Reset) {
            if (age >= cfg_.cooldown_ms * 1000LL) {
                state_ = FallState::Daily;
                angle_deg = -1;
                peak_g = peak_dps = active_fraction = 0;
                reason = "rearmed";
            }
            return;
        }
        if (accel_g < cfg_.impact_g && gyro_dps < cfg_.turn_dps) return;
        // [Co] 冻结冲击之前一秒内平稳样本的均值，候选、事后观察均不覆盖它。
        baseline_ = {};
        int count = 0;
        for (const auto& point : history_) {
            if (point.us < 0 || point.us >= us || us - point.us > cfg_.history_ms * 1000LL) continue;
            baseline_.x += point.value.x;
            baseline_.y += point.value.y;
            baseline_.z += point.value.z;
            ++count;
        }
        have_baseline_ = count > 0 && norm(baseline_) > 0;
        newest_age_ms = baseline_time_ >= 0 ? (us - baseline_time_) / 1000 : -1;
        snapshot_count = count;
        baseline_source = "一秒快照";
        if (have_baseline_) baseline_ = {baseline_.x/count, baseline_.y/count, baseline_.z/count};
        else if (count == 0 && baseline_time_ >= 0 && us - baseline_time_ <= cfg_.fallback_ms * 1000LL) {
            baseline_ = last_stable_;
            have_baseline_ = true;
            baseline_source = "八秒内最近估计";
            snapshot_count = 1;
        } else if (!have_baseline_) {
            if (count > 0) baseline_source = "方向抵消";
            else if (baseline_time_ >= 0) baseline_source = "旧基线已过期";
            else baseline_source = rebuilding_after_gap_ ? "采样缺口后重建" : "平稳时间不足";
        }
        state_ = FallState::Candidate;
        reason = accel_g >= cfg_.impact_g ? "impact" : "rapid turn";
        entered_ = us;
        stable_start_ = -1;
        peak_g = accel_g;
        peak_dps = gyro_dps;
        return;
    }
    if (state_ == FallState::Candidate) {
        peak_g = std::max(peak_g, accel_g);
        peak_dps = std::max(peak_dps, gyro_dps);
        if (age < cfg_.event_ms * 1000LL) return;
        if (!have_baseline_) { FinishEvent(us, "missing recent baseline"); return; }
        if (peak_g < cfg_.supporting_g || peak_dps < cfg_.supporting_dps) {
            FinishEvent(us, "isolated impact or turn");
            return;
        }
        state_ = FallState::Observe;
        reason = "impact and rotation; observing recovery";
        entered_ = us;
        observed_ = active_ = 0;
        angle_deg = -1;
        return;
    }
    ++observed_;
    if (!quiet) ++active_;
    active_fraction = static_cast<float>(active_) / observed_;
    if (StableGravity(us, a, quiet, gravity)) {
        float cosine = dot(baseline_,gravity) / (norm(baseline_)*norm(gravity));
        angle_deg = std::acos(std::clamp(cosine, -1.f, 1.f)) * 57.29578f;
    }
    if (age < cfg_.observe_ms * 1000LL) return;
    if (angle_deg < 0) FinishEvent(us, "no stable post-event gravity");
    else if (angle_deg < cfg_.changed_deg) FinishEvent(us, "posture recovered or little change");
    else if (active_fraction > cfg_.max_active) FinishEvent(us, "ongoing activity");
    else {
        state_ = FallState::Pending;
        reason = "impact+rotation, changed posture, limited recovery activity";
    }
}
