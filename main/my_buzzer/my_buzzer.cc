// my_buzzer.cc
#include "my_buzzer.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {
constexpr char kTag[] = "MyBuzzer";
constexpr uint32_t kBuzzerOnLevel = 0;
constexpr uint32_t kBuzzerOffLevel = 1;
}  // namespace

MyBuzzer::MyBuzzer(gpio_num_t gpio_num) : gpio_(gpio_num) {
}

MyBuzzer::~MyBuzzer() {
    // [Co] 板级对象常驻；销毁前调用方必须停止所有并发访问。
    if (off_timer_) {
        esp_timer_stop(off_timer_);
        esp_timer_delete(off_timer_);
    }
}

void MyBuzzer::Init() {
    ESP_ERROR_CHECK(GPIO_IS_VALID_OUTPUT_GPIO(gpio_) ? ESP_OK : ESP_ERR_INVALID_ARG);
    esp_timer_create_args_t args = {};
    args.callback = OffTimerCallback;
    args.arg = this;
    args.name = "buzzer_off";
    ESP_ERROR_CHECK(esp_timer_create(&args, &off_timer_));
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << gpio_),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));

    // 低电平有效的蜂鸣器在初始化完成后默认关闭。
    // 上电提示音应由板级初始化代码按产品需求显式调用 TurnOn() 或 Beep()。
    TurnOff();
    ESP_LOGI(kTag, "Initialized on GPIO%d (active low)", gpio_);
}

void MyBuzzer::TurnOn() {
    StartContinuousBeep();
}

void MyBuzzer::TurnOff() {
    Stop();
}

void MyBuzzer::Toggle() {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(off_timer_);
    off_deadline_us_ = 0;
    SetLevelLocked(!alarm_on_);
}

void MyBuzzer::Beep(uint32_t duration_ms) {
    TurnOn();
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    TurnOff();
}

// [Co] 锁内同时更新电平与软件状态，旧定时器回调不能关闭新一次响铃。
void MyBuzzer::SetLevelLocked(bool on) {
    alarm_on_ = on;
    on = alarm_on_ || fall_on_;
    ESP_ERROR_CHECK(gpio_set_level(gpio_, on ? kBuzzerOnLevel : kBuzzerOffLevel));
    is_on_ = on;
}

void MyBuzzer::StartContinuousBeep() {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(off_timer_);
    off_deadline_us_ = 0;
    SetLevelLocked(true);
}

void MyBuzzer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(off_timer_);
    off_deadline_us_ = 0;
    SetLevelLocked(false);
}

void MyBuzzer::BeepFor(uint32_t duration_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    esp_timer_stop(off_timer_);
    if (duration_ms == 0) {
        off_deadline_us_ = 0;
        SetLevelLocked(false);
        return;
    }
    off_deadline_us_ = esp_timer_get_time() + static_cast<int64_t>(duration_ms) * 1000;
    SetLevelLocked(true);
    ESP_ERROR_CHECK(esp_timer_start_once(off_timer_, static_cast<uint64_t>(duration_ms) * 1000));
}

void MyBuzzer::OffTimerCallback(void* arg) {
    auto* self = static_cast<MyBuzzer*>(arg);
    std::lock_guard<std::mutex> lock(self->mutex_);
    if (self->off_deadline_us_ != 0 && esp_timer_get_time() >= self->off_deadline_us_) {
        self->off_deadline_us_ = 0;
        self->SetLevelLocked(false);
    }
}

bool MyBuzzer::IsOn() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return is_on_;
}

// [Co] 跌倒提示具有强制响优先权；解除时立即恢复普通通道此刻应有的状态。
void MyBuzzer::SetFallAlert(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    fall_on_ = on;
    SetLevelLocked(alarm_on_);
}
