#include "fall_monitor.h"
#include "business_mqtt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
#include <cstdio>
#include <cstring>
#include <ctime>
#include <stdexcept>

namespace {
constexpr char tag[] = "Fall";
constexpr int period_ms = 20;
constexpr int rail_counts = 32760; // [Co] ADC 计数，降低阈值会计入更多接近满量程的样本。
constexpr int tone_period_ms = 3000; // [Co] ms，调大让两声间隔更久。
constexpr int tone_ms = 350;         // [Co] ms，调大让每声更长。
constexpr const char* labels[] = {"unlabeled","still","walk","stairs_up","stairs_down","sit","bend","lie","table"};
}

void FallMonitor::Start(MyMpu6050* sensor, MyBuzzer* buzzer, Display* display) {
    sensor_ = sensor;
    detector_ = FallDetector{};
    buzzer_ = buzzer;
    display_ = display;
    commands_ = xQueueCreate(8, sizeof(Action));
    if (!commands_ || xTaskCreate([](void* arg) { static_cast<FallMonitor*>(arg)->Run(); },
            "mpu6050_task", 5120, this, 3, nullptr) != pdPASS) {
        if (commands_) vQueueDelete(commands_);
        commands_ = nullptr;
        ESP_LOGE(tag, "Monitor unavailable: allocation failed");
    }
}

void FallMonitor::Post(Action action) {
    if (!commands_ || xQueueSend(commands_, &action, 0) != pdTRUE)
        ESP_LOGW(tag, "Button event unavailable");
}

void FallMonitor::Prompt(bool help, int64_t us) {
    alert_start_ = us;
    buzzer_->SetFallAlert(true);
    tone_ = true;
    display_->ShowNotification(help ? "本地求助中" : "你还好吗？", 30000);
    ESP_LOGW(tag, "%s", help ? "Manual help requested" : "Local confirmation requested");
    active_event_id_ = BusinessMqtt::GetInstance().PublishFallEvent(
        help ? "manual_help" : "fall_detected",
        detector_.peak_g, detector_.peak_dps, detector_.angle_deg);
}

void FallMonitor::ClearAlert(int64_t us, const char* reason, const char* event, const char* notification) {
    alert_start_ = -1;
    buzzer_->SetFallAlert(false);
    tone_ = false;
    detector_.Reset(us, reason);
    display_->ShowNotification(notification);
    BusinessMqtt::GetInstance().PublishFallEvent(
        event, detector_.peak_g, detector_.peak_dps, detector_.angle_deg, active_event_id_);
    active_event_id_.clear();
    ESP_LOGI(tag, "reset: %s", reason);
}

void FallMonitor::Acknowledge(const std::string& event_id, int64_t expires_at) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Recheck after taking the lock: waiting for sampling must not extend a command's lifetime.
    const auto now = time(nullptr);
    if (now < 1700000000 || expires_at <= static_cast<int64_t>(now))
        throw std::invalid_argument("Command expired or clock not synchronized");
    if (!commands_ || event_id.empty()) throw std::invalid_argument("Fall monitoring unavailable or invalid event_id");
    // Another APP may confirm the same event with a different request_id.
    if (event_id == acknowledged_event_id_) return;
    if (alert_start_ < 0 || event_id != active_event_id_)
        throw std::invalid_argument("No matching active fall alert");
    acknowledged_event_id_ = event_id;
    ClearAlert(esp_timer_get_time(), "APP acknowledgement", "fall_acknowledged", "已确认安全，跌倒提醒已停止");
}

void FallMonitor::Handle(Action action, int64_t us) {
    if (action == Action::NextLabel) {
        label_ = (label_ + 1) % (sizeof(labels)/sizeof(labels[0]));
        ESP_LOGI(tag, "CSV label=%s", labels[label_]);
    } else if (action == Action::Help) {
        Prompt(true, us);
    } else if (alert_start_ >= 0) {
        ClearAlert(us, "button acknowledgement", "fall_cancelled", "已取消本地提醒");
    }
}

void FallMonitor::Sample(int64_t us, const Mpu6050Data& d) {
    bool rail = false;
    for (int value : d.raw) rail |= value <= -rail_counts || value >= rail_counts;
    if (rail) ++clipped_;
    auto before = detector_.state();
    detector_.Update(us, {d.accel_x,d.accel_y,d.accel_z}, {d.gyro_x,d.gyro_y,d.gyro_z});
    auto state = detector_.state();
    if (state != before) {
        if (state == FallState::Candidate) {
            ESP_LOGI(tag, "触发帧 基线=%s 最近估计距今=%.0fms 有效估计数=%d",
                     detector_.baseline_source, static_cast<double>(detector_.newest_age_ms), detector_.snapshot_count);
            if (std::strcmp(detector_.reason, "rapid turn") == 0 && us >= next_gyro_log_us_) {
                next_gyro_log_us_ = us + 5000000;
                uint8_t config = 0;
                bool ok = sensor_->ReadGyroConfig(config);
                ESP_LOGI(tag, "触发帧 gyro_raw=%d,%d,%d gyro_dps=%.1f,%.1f,%.1f GYRO_CONFIG=0x%02x read_ok=%d expected=0x10",
                         d.raw[3], d.raw[4], d.raw[5], d.gyro_x, d.gyro_y, d.gyro_z, config, ok);
            }
        }
        if (state == FallState::Reset && std::strcmp(detector_.reason, "missing recent baseline") == 0) {
            uint8_t config = 0;
            bool ok = sensor_->ReadAccelConfig(config);
            ESP_LOGW(tag, "候选结束诊断帧 live=%.2fg raw_xyz=%d,%d,%d accel_config=0x%02x read_ok=%d expected=0x10",
                     detector_.accel_g, d.raw[0], d.raw[1], d.raw[2], config, ok);
        }
        char angle[24] = "暂不可算";
        if (detector_.angle_deg >= 0) snprintf(angle, sizeof(angle), "%.0f°", detector_.angle_deg);
        ESP_LOGI(tag, "%s -> %s: %s; 事件峰值=%.2fg %.0fdps 当前帧=%.2fg %.0fdps angle=%s active=%.2f lost=%u rail=%u",
                 FallStateName(before), FallStateName(state), detector_.reason, detector_.peak_g,
                 detector_.peak_dps, detector_.accel_g, detector_.gyro_dps, angle, detector_.active_fraction, lost_, clipped_);
        if (state == FallState::Pending && alert_start_ < 0) Prompt(false, us);
    }
#ifdef CONFIG_WAIST_FALL_CSV
    // [Co] 秒和微秒分开打印，兼容当前工程的 nano printf。
    printf("FALLCSV,%lu.%06lu,%d,%d,%d,%d,%d,%d,%.3f,%.2f,%.1f,%.2f,%s,%s,%u,%u\n",
           (unsigned long)(us/1000000), (unsigned long)(us%1000000), d.raw[0],d.raw[1],d.raw[2],
           d.raw[3],d.raw[4],d.raw[5], detector_.accel_g, detector_.gyro_dps, detector_.angle_deg,
           detector_.active_fraction, FallStateName(state), labels[label_], lost_, clipped_);
#endif
}

void FallMonitor::Run() {
    TickType_t scheduled = xTaskGetTickCount();
    constexpr TickType_t period = pdMS_TO_TICKS(period_ms);
    static_assert(period > 0 && period * 1000 == period_ms * configTICK_RATE_HZ);
    int64_t report = esp_timer_get_time();
    unsigned last_lost = 0, last_rail = 0;
    ESP_LOGI(tag, "50 Hz monitor; IMU=%s", sensor_ ? "ready" : "offline; buttons only");
#ifdef CONFIG_WAIST_FALL_CSV
    puts("FALLCSV,time_s,ax_raw,ay_raw,az_raw,gx_raw,gy_raw,gz_raw,a_g,w_dps,angle_deg,active_fraction,state,label,lost,rail");
#endif
    for (;;) {
        {
            // Serialize sampling, buttons and remote acknowledgement.
            std::lock_guard<std::mutex> lock(mutex_);
            Action action;
            while (xQueueReceive(commands_, &action, 0) == pdTRUE) Handle(action, esp_timer_get_time());
            if (sensor_) {
                Mpu6050Data d;
                if (sensor_->ReadData(d)) Sample(esp_timer_get_time(), d);
                else ++lost_;
            }
            int64_t now = esp_timer_get_time();
            if (alert_start_ >= 0) {
                bool on = ((now-alert_start_)/1000 % tone_period_ms) < tone_ms;
                if (on != tone_) {
                    buzzer_->SetFallAlert(on);
                    tone_ = on;
                }
            }
            if (now - report >= 10000000) {
                if (last_lost != lost_ || last_rail != clipped_)
                    ESP_LOGW(tag, "sample quality totals: lost=%u near_rail=%u", lost_, clipped_);
                last_lost = lost_;
                last_rail = clipped_;
                report = now;
            }
        }
        // [Co] 错过节拍时跳过并计数，禁止用突发连读补造历史样本。
        TickType_t missed = (xTaskGetTickCount() - scheduled) / period;
        scheduled += missed * period;
        if (sensor_) lost_ += missed;
        vTaskDelayUntil(&scheduled, period);
    }
}
