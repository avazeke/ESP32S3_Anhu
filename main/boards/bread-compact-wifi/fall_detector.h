#pragma once
#include <cstdint>

struct FallConfig {
    float impact_g = 2.2f;          // [Co] g，调高会排除更多重坐，也会漏掉轻撞。
    float turn_dps = 180;           // [Co] °/s，调高需要更快转动才能成为候选。
    float supporting_g = 1.45f;     // [Co] g，调低允许转动候选伴随更轻的冲击。
    float supporting_dps = 95;      // [Co] °/s，调低允许冲击候选伴随更慢的转动。
    float gravity_error_g = .18f;   // [Co] g，调大允许离 1 g 更远的帧参与估计。
    float quiet_dps = 35;           // [Co] °/s，调大允许更多事后动作。
    float gravity_spread_g = .18f;  // [Co] g，调大允许平稳窗内更大的方向波动。
    float changed_deg = 40;         // [Co] 度，调高需要更大的前后姿态差。
    float max_active = .45f;        // [Co] 事后活动帧占比，调高允许更多活动。
    int stable_ms = 300;            // [Co] ms，调长使重力估计更稳，也更难获得基线。
    static constexpr int baseline_step_ms = 100; // [Co] 每 100 ms 缓存一个合格的重力估计。
    static constexpr int history_ms = 1000; // [Co] 只冻结撞击前这一秒的有效基线。
    float filter_ms = 150; // [Co] ms，调大使重力低通更平滑，跟随姿态更慢。
    int fallback_ms = 8000; // [Co] 最近一秒没有平稳数据时，旧基线最多可沿用的毫秒数。
    int event_ms = 700;             // [Co] ms，调长容许冲击与转动相隔更久。
    int observe_ms = 1800;          // [Co] ms，调长给恢复动作更多时间，提醒更晚。
    int max_gap_ms = 65;            // [Co] ms，调小会更早丢弃缺帧的证据。
    int cooldown_ms = 2200;         // [Co] ms，调长降低重复提示，也推迟下一次检测。
};

struct FallVector { float x, y, z; };
enum class FallState { Daily, Candidate, Observe, Pending, Reset };
const char* FallStateName(FallState state);

class FallDetector {
public:
    explicit FallDetector(FallConfig config = {}) : cfg_(config) {}
    void Update(int64_t us, FallVector accel, FallVector gyro);
    void Reset(int64_t us, const char* why);
    FallState state() const { return state_; }
    const char* reason = "monitoring";
    const char* baseline_source = "平稳时间不足";
    int snapshot_count = 0;
    int64_t newest_age_ms = -1;
    float accel_g = 0, gyro_dps = 0, angle_deg = -1, active_fraction = 0;
    float peak_g = 0, peak_dps = 0;

private:
    FallConfig cfg_;
    FallState state_ = FallState::Daily;
    int64_t previous_ = -1, entered_ = 0, stable_start_ = -1, baseline_time_ = -1;
    FallVector filtered_{}, anchor_{}, baseline_{}, last_stable_{};
    struct GravityPoint { int64_t us = -1; FallVector value{}; };
    GravityPoint history_[FallConfig::history_ms / FallConfig::baseline_step_ms]{};
    unsigned next_ = 0;
    int64_t filter_time_ = -1;
    int active_ = 0, observed_ = 0;
    bool have_baseline_ = false;
    bool rebuilding_after_gap_ = false;
    void FinishEvent(int64_t us, const char* why);
    void ClearHistory();
    bool StableGravity(int64_t us, FallVector a, bool quiet, FallVector& mean);
};
