#pragma once

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "alarm_policy.h"

class MyBuzzer;

// [Co] 时间戳一律使用 UTC；显示和每天重复通过 localtime_r/mktime 转换。
enum class AlarmType { NORMAL, WAKEUP, MEDICINE, CUSTOM };
enum class AlarmState { IDLE, RINGING_BUZZER, SPEAKING };
struct Alarm {
    int id;
    time_t target_time;
    bool is_relative;
    AlarmType type;
    char custom_text[32];
    bool repeat_daily;
};

class AlarmManager {
public:
    static AlarmManager& GetInstance();
    void Init(MyBuzzer* buzzer);
    void StartTimeSync();
    int SetAlarm(int hour, int minute, int second, AlarmType type, const std::string& text,
                 bool relative, int duration_minutes, int duration_seconds,
                 bool repeat_daily = false);
    int DeleteAlarm(int hour, int minute);
    int DeleteAlarmById(int id);
    std::string Query();
    void StopAlarm();
    bool HandleVoiceInput(const std::string& text);
    void OnTtsStopped();
    bool IsCurrent(uint32_t generation);
    bool IsActive();
    void RegisterMcpTools();

private:
    AlarmManager() = default;
    static void TimerCallback(void* arg);
    static void WorkerEntry(void* arg);
    void Run();
    void TickLocked();
    void ArmLocked();
    void LoadLocked();
    void SaveLocked(const std::vector<Alarm>& alarms);
    void StopLocked(const char* reason);
    std::mutex mutex_;
    std::vector<Alarm> alarms_;
    MyBuzzer* buzzer_ = nullptr;
    esp_timer_handle_t timer_ = nullptr;
    TaskHandle_t worker_ = nullptr;
    std::atomic<bool> time_ready_{false};
    bool sntp_started_ = false;
    AlarmState state_ = AlarmState::IDLE;
    Alarm active_{};
    uint32_t generation_ = 0;
    int64_t started_us_ = 0;
    int64_t next_speech_us_ = 0;
    // [Co] 服务空闲断开后，闹钟期间按固定间隔重试打开语音通道。
    int64_t next_listen_retry_us_ = 0;
    AlarmPolicy::BuzzerPattern normal_buzzer_;
    bool waiting_tts_ = false;
    bool stream_stopped_ = false;
    int64_t tts_requested_us_ = 0;
    int legacy_hour_ = -1;
    int legacy_minute_ = -1;
    time_t armed_target_ = 0;
    int64_t armed_clock_offset_ = 0;
};
