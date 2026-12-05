"""Native tests for alarm timing, stop phrases and the production listening handlers.

The Application handlers are compiled verbatim from application.cc with fake
network/audio/UI dependencies; they are not reimplemented in this test.
"""
import argparse
from pathlib import Path
import shutil
import subprocess


MOCKS = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include "alarm_policy.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define MAIN_EVENT_ALARM_LISTENING (1 << 13)
inline int event_bits = 0;
inline void xEventGroupSetBits(void*, int bits) { event_bits |= bits; }
enum DeviceState { kDeviceStateIdle, kDeviceStateListening, kDeviceStateSpeaking, kDeviceStateConnecting,
    kDeviceStateActivating, kDeviceStateStarting, kDeviceStateWifiConfiguring, kDeviceStateAudioTesting };
enum ListeningMode { kListeningModeManualStop, kListeningModeAutoStop, kListeningModeRealtime };
constexpr int kAbortReasonNone = 0;
class AlarmManager {
public:
    bool active = false;
    static AlarmManager& GetInstance() { static AlarmManager a; return a; }
    bool IsActive() const { return active; }
};
struct Protocol {
    bool opened = true, open_ok = true;
    int opens = 0, stops = 0;
    std::vector<ListeningMode> starts;
    bool IsAudioChannelOpened() const { return opened; }
    bool OpenAudioChannel() { ++opens; opened = open_ok; return open_ok; }
    void SendStartListening(ListeningMode mode) { starts.push_back(mode); }
    void SendStopListening() { ++stops; }
};
struct AudioService {
    bool running = true;
    int enables = 0;
    bool IsAudioProcessorRunning() const { return running; }
    void EnableVoiceProcessing(bool on) { running = on; ++enables; }
    void EnableAudioTesting(bool) {}
};
class Application {
public:
    DeviceState state = kDeviceStateIdle;
    std::unique_ptr<Protocol> protocol_ = std::make_unique<Protocol>();
    AudioService audio_service_;
    std::atomic<bool> local_alarm_speech_{false};
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    void* event_group_ = nullptr;
    int aborts = 0;
    std::vector<std::function<void()>> tasks;
    DeviceState GetDeviceState() const { return state; }
    void SetDeviceState(DeviceState value) { state = value; }
    void AbortSpeaking(int) { ++aborts; }
    void Schedule(std::function<void()>&& f) { tasks.push_back(std::move(f)); }
    void Drain() { auto pending = std::move(tasks); tasks.clear(); for (auto& f : pending) f(); }
    void StartAlarmListening();
    void HandleAlarmListeningEvent();
    void HandleStartListeningEvent();
    void HandleStopListeningEvent();
    void ContinueOpenAudioChannel(ListeningMode);
    void SetListeningMode(ListeningMode);
};
'''

TESTS = r'''
void test_policy() {
    assert(AlarmPolicy::DurationUs(true) == 10000000);
    assert(AlarmPolicy::DurationUs(false) == 60000000);
    for (const char* text : {"收到", "停止", "别吵了", "关闭闹钟", "停止闹钟", "关掉闹钟", "关闭提醒", "停止提醒", "停一下",
                             " 收到！ ", "小智，停止。", "你好小智，关闭闹钟！", "小智小智，别吵了。",
                             "停下", "停下来", "我知道了", "我已经知道了", "知道了", "明白了", "不用说了", "别再说了",
                             "小智，停下来吧！", "不用说了，我知道了。", "好了，不用提醒了。", "请你停下来，谢谢。",
                             "不用说了我知道了", "小智，麻烦你把闹钟关掉吧，谢谢你！", "我知道了，你停下来吧", "现在停止播报。"})
        assert(AlarmPolicy::IsStopPhrase(text));
    for (const char* text : {"", "吃饭啦", "不要停止", "不要关闭闹钟", "十秒后停止闹钟", "关闭闹钟了吗", "我还没有收到", "小智不要停止",
                             "不要停下", "别停下来", "我不知道", "我还不知道", "我知道了但是不要停", "我知道了，先别停止", "五秒后停下来",
                             "如果我说停下来会怎样", "停下来是什么意思", "我知道了明天再提醒", "停不下来", "请问我知道了吗"})
        assert(!AlarmPolicy::IsStopPhrase(text));
    AlarmPolicy::BuzzerPattern p;
    const int64_t start = 1000000;
    p.Start(start, AlarmPolicy::DurationUs(true));
    assert(p.Tick(start) == 200);
    assert(p.Tick(start + 250000) == -1);
    assert(p.Tick(start + 1999999) == -1);
    assert(p.Tick(start + 2000000) == 200);
    assert(p.Tick(start + 2500000) == -1);
    assert(p.Tick(start + 4000000) == 200);
    assert(p.Tick(start + 4500000) == -1);
    assert(p.Tick(start + 10000000) == 0);
    assert(p.Tick(start + 20000000) == 0);
    // Regression: the former raw-VAD ducking policy could suppress every beep
    // after the first. The full ten-second schedule must contain five pulses.
    p.Start(start, 10000000);
    std::vector<int64_t> pulse_times;
    for (int64_t elapsed = 0; elapsed < 10000000; elapsed += 250000) {
        if (p.Tick(start + elapsed) > 0) pulse_times.push_back(elapsed);
    }
    assert(pulse_times == std::vector<int64_t>({0,2000000,4000000,6000000,8000000}));
    p.Start(start, 10000000);
    assert(p.Tick(start) == 200);
    assert(p.Tick(start + 5500000) == 200);
    assert(p.Tick(start + 5500001) == -1); // Missed polls must not cause a burst of catch-up beeps.
    p.Start(start, 10000000);
    assert(p.Tick(start + 9900000) == 100); // Last pulse cannot exceed the remaining lifetime.
    puts("PASS: normal/speech deadlines, five repeated pulses, quiet gaps, late polling, restart, last pulse, accepted phrases and negation rejection");
}

void test_listening() {
    auto& alarm = AlarmManager::GetInstance();
    alarm.active = true;
    {
        // The reported bug: the mic was already listening, so a generic
        // push-to-talk request did nothing. It must now send realtime explicitly.
        Application app; app.state = kDeviceStateListening; app.listening_mode_ = kListeningModeManualStop;
        app.HandleStartListeningEvent();
        assert(app.listening_mode_ == kListeningModeRealtime);
        assert(app.protocol_->starts == std::vector<ListeningMode>{kListeningModeRealtime});
        assert(app.audio_service_.enables == 0); // Keep the existing input stream intact.
        app.HandleStopListeningEvent();
        assert(app.protocol_->stops == 0 && app.state == kDeviceStateListening);
        assert(event_bits & MAIN_EVENT_ALARM_LISTENING);
    }
    {
        Application app; app.state = kDeviceStateListening; app.audio_service_.running = false;
        app.HandleAlarmListeningEvent();
        assert(app.audio_service_.running && app.audio_service_.enables == 1);
        assert(app.listening_mode_ == kListeningModeRealtime);
    }
    {
        Application app; app.protocol_->opened = false;
        app.HandleAlarmListeningEvent();
        assert(app.state == kDeviceStateConnecting && app.tasks.size() == 1);
        app.Drain();
        assert(app.protocol_->opens == 1 && app.state == kDeviceStateListening);
        assert(app.listening_mode_ == kListeningModeRealtime);
    }
    {
        Application app; app.protocol_->opened = false;
        app.HandleAlarmListeningEvent(); alarm.active = false; app.Drain();
        assert(app.protocol_->opens == 0 && app.state == kDeviceStateIdle);
        alarm.active = true;
    }
    {
        Application app; app.state = kDeviceStateSpeaking; app.local_alarm_speech_ = true;
        app.HandleAlarmListeningEvent();
        assert(app.state == kDeviceStateSpeaking && app.aborts == 0);
        assert(app.protocol_->starts == std::vector<ListeningMode>{kListeningModeRealtime});
    }
    {
        Application app; app.state = kDeviceStateSpeaking;
        app.HandleAlarmListeningEvent();
        assert(app.state == kDeviceStateListening && app.aborts == 1);
        assert(app.listening_mode_ == kListeningModeRealtime);
    }
    {
        Application app; app.state = kDeviceStateActivating;
        app.HandleStartListeningEvent();
        assert(app.state == kDeviceStateActivating && app.protocol_->starts.empty());
    }
    {
        Application app; app.protocol_.reset();
        app.HandleAlarmListeningEvent(); assert(app.state == kDeviceStateIdle);
    }
    {
        Application app; app.state = kDeviceStateListening;
        app.SetListeningMode(kListeningModeAutoStop);
        assert(app.protocol_->starts.back() == kListeningModeRealtime);
    }
    alarm.active = false;
    {
        Application app; app.HandleStartListeningEvent();
        assert(app.listening_mode_ == kListeningModeManualStop && app.state == kDeviceStateListening);
        app.HandleStopListeningEvent(); assert(app.protocol_->stops == 1 && app.state == kDeviceStateIdle);
        const auto opens = app.protocol_->opens;
        app.HandleAlarmListeningEvent(); assert(app.protocol_->opens == opens);
    }
    puts("PASS: production listening handlers, existing/opening channels, realtime selection, late cancellation, activation guards, touch release and local playback preservation");
}

int main() { test_policy(); test_listening(); }
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=shutil.which("g++"))
    args = parser.parse_args()
    if not args.cxx:
        parser.error("Native g++ is required")
    root = Path(__file__).resolve().parent.parent
    work = root / "build-emqx/alarm-controls-tests"
    work.mkdir(parents=True, exist_ok=True)
    app_path = root / "main/application.cc"
    source = app_path.read_text(encoding="utf-8")
    functions = []
    for method in ["StartAlarmListening()", "ContinueOpenAudioChannel(ListeningMode mode)",
                   "HandleStartListeningEvent()", "HandleAlarmListeningEvent()", "HandleStopListeningEvent()",
                   "SetListeningMode(ListeningMode mode)"]:
        start = source.index("void Application::" + method + " {")
        end = source.index("\n}\n", start) + 3
        line = source.count("\n", 0, start) + 1
        functions.append(f'\n#line {line} "{app_path.as_posix()}"\n' + source[start:end])
    test_source = work / "test.cc"
    test_source.write_text(MOCKS + "\n".join(functions) + '\n#line 1 "alarm_controls_tests"\n' + TESTS, encoding="utf-8")
    exe = work / "alarm_controls_test.exe"
    subprocess.run([args.cxx, "-std=c++17", "-D_GLIBCXX_ASSERTIONS", "-finput-charset=UTF-8", "-fexec-charset=UTF-8",
                    "-I" + str(root / "main"), str(test_source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
