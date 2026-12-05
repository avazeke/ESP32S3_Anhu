// my_buzzer.h
#ifndef _MY_BUZZER_H_
#define _MY_BUZZER_H_

#include <driver/gpio.h>
#include <stdint.h>
#include <mutex>
#include <esp_timer.h>

class MyBuzzer {
public:
    MyBuzzer(gpio_num_t gpio_num);
    ~MyBuzzer();

    void Init();                       // 初始化GPIO
    void TurnOn();                     // 触发蜂鸣（低电平）
    void TurnOff();                    // 关闭蜂鸣（高电平）
    void Toggle();                     // 翻转状态
    void Beep(uint32_t duration_ms);   // 蜂鸣一段时间后自动关闭（阻塞）
    // [Co] 非阻塞响铃；重复调用会重新计时，Stop 会取消延时关闭。
    void BeepFor(uint32_t duration_ms);
    void StartContinuousBeep();
    void Stop();
    void SetFallAlert(bool on);
    bool IsOn() const;

private:
    gpio_num_t gpio_;
    bool alarm_on_ = false;
    bool fall_on_ = false;
    bool is_on_ = false;
    mutable std::mutex mutex_;
    esp_timer_handle_t off_timer_ = nullptr;
    int64_t off_deadline_us_ = 0;
    void SetLevelLocked(bool on);
    static void OffTimerCallback(void* arg);
};

#endif // _MY_BUZZER_H_
