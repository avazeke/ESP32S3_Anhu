#pragma once
#include "fall_detector.h"
#include "my_mpu6050.h"
#include "my_buzzer.h"
#include "display.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <mutex>
#include <string>

class FallMonitor {
public:
    enum class Action { Cancel, Help, NextLabel };
    void Start(MyMpu6050* sensor, MyBuzzer* buzzer, Display* display);
    void Post(Action action);
    // Called by the MQTT worker. Serialized with sampling and local buttons.
    void Acknowledge(const std::string& event_id, int64_t expires_at);
private:
    void Run();
    void Handle(Action action, int64_t us);
    void Prompt(bool help, int64_t us);
    void ClearAlert(int64_t us, const char* reason, const char* event, const char* notification);
    void Sample(int64_t us, const Mpu6050Data& data);
    MyMpu6050* sensor_ = nullptr;
    MyBuzzer* buzzer_ = nullptr;
    Display* display_ = nullptr;
    QueueHandle_t commands_ = nullptr;
    FallDetector detector_;
    std::mutex mutex_;
    std::string active_event_id_;
    std::string acknowledged_event_id_;
    int64_t next_gyro_log_us_ = 0;
    int64_t alert_start_ = -1;
    bool tone_ = false;
    unsigned label_ = 0, lost_ = 0, clipped_ = 0;
};
