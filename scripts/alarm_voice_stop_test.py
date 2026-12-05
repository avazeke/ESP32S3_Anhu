"""Exercise real voice-alarm cancellation while TTS is queued, playing or finished.

Compiles the production stop handlers and local TTS worker with fake hardware,
ASR transport and timers. Uses the actual Chinese stop-phrase parser.
"""
import argparse
from pathlib import Path
import shutil
import subprocess

from local_tts_test import MOCKS


HARNESS = r'''
#include "mocks.h"
#include <algorithm>
#include <ctime>
#include <mutex>
#include <string_view>
using esp_timer_handle_t = void*;
using TaskHandle_t = void*;
inline int64_t esp_timer_get_time() { return 10000000; }
#include "local_tts.h"
#define private public
#include "alarm_manager.h"
#undef private

class MyBuzzer {
public:
    bool sounding = true;
    void Stop() { sounding = false; }
};
enum DeviceState { kDeviceStateIdle, kDeviceStateSpeaking, kDeviceStateListening };
enum ListeningMode { kListeningModeAutoStop, kListeningModeRealtime };
constexpr int kAbortReasonNone = 0;
struct Protocol {
    int starts = 0;
    bool IsAudioChannelOpened() const { return true; }
    void SendStartListening(ListeningMode) { ++starts; }
};
struct AudioService {
    int resets = 0;
    std::vector<LocalTts::IsCurrent> queued;
    bool IsAudioProcessorRunning() const { return true; }
    void EnableVoiceProcessing(bool) {}
    void ResetDecoder() { ++resets; queued.clear(); }
};
class Application {
public:
    static Application& GetInstance() { static Application app; return app; }
    std::vector<std::function<void()>> main_tasks;
    std::atomic<bool> local_alarm_speech_{false}, alarm_speech_cancelled_{false};
    uint32_t alarm_speech_generation_ = 0;
    int aborts = 0;
    DeviceState state = kDeviceStateSpeaking;
    ListeningMode listening_mode_ = kListeningModeRealtime;
    std::unique_ptr<Protocol> protocol_ = std::make_unique<Protocol>();
    AudioService audio_service_;
    void Schedule(std::function<void()>&& f) { main_tasks.push_back(std::move(f)); }
    DeviceState GetDeviceState() const { return state; }
    void SetDeviceState(DeviceState s) { state = s; }
    ListeningMode GetDefaultListeningMode() { return kListeningModeAutoStop; }
    void AbortSpeaking(int) { ++aborts; }
    void StopAlarmSpeech();
    void Drain() { auto pending = std::move(main_tasks); main_tasks.clear(); for (auto& f : pending) f(); }
};
'''

TESTS = r'''
int main() {
    auto& manager = AlarmManager::GetInstance();
    auto& app = Application::GetInstance();
    auto& tts = LocalTts::GetInstance();
    MyBuzzer buzzer;
    manager.buzzer_ = &buzzer;
    Alarm future{}; future.id = 42; future.target_time = 2000000000;
    manager.alarms_.push_back(future);
    for (AlarmType type : {AlarmType::CUSTOM, AlarmType::MEDICINE, AlarmType::WAKEUP}) {
        for (int stage = 0; stage < 3; ++stage) {
            assert(tasks.empty() && !tts.IsBusy());
            manager.state_ = AlarmState::SPEAKING;
            manager.active_.type = type;
            const uint32_t token = ++manager.generation_;
            manager.waiting_tts_ = true;
            manager.stream_stopped_ = false;
            manager.started_us_ = 5000000;
            buzzer.sounding = true;
            app.main_tasks.clear(); app.audio_service_.queued.clear();
            app.audio_service_.resets = 0; app.aborts = 0; app.state = kDeviceStateSpeaking;
            app.local_alarm_speech_ = true; app.alarm_speech_cancelled_ = false;
            int stale_repeats = 0, finished = 0;
            // A queued repeat/completion from the old alarm must become invalid.
            app.Schedule([&manager, token, &stale_repeats]() { if (manager.IsCurrent(token)) ++stale_repeats; });
            const char* phrase = stage == 0 ? "停下" : stage == 1 ? "停下来" : "不用说了，我知道了。";
            bool accepted = false;
            auto sink = [&](std::vector<int16_t>&&, const LocalTts::IsCurrent& current) {
                app.audio_service_.queued.push_back(current);
                if (stage == 1 && !accepted) accepted = manager.HandleVoiceInput(phrase);
                return true;
            };
            assert(tts.Speak("吃饭", 24000, sink, [&](bool) { ++finished; }));
            if (stage == 0) { // Cancel before synthesis begins.
                assert(tts.IsBusy()); accepted = manager.HandleVoiceInput(phrase);
                run_task();
                assert(app.audio_service_.queued.empty() && finished == 0);
            } else if (stage == 1) { // Cancel inside PCM emission, while synthesis is active.
                run_task(); assert(finished == 0);
            } else { // Synthesis ended, but audio is still queued/repeating later.
                run_task(); assert(finished == 1 && !app.audio_service_.queued.empty());
                accepted = manager.HandleVoiceInput(phrase);
            }
            assert(accepted && !manager.IsActive() && !manager.IsCurrent(token));
            assert(!buzzer.sounding && !manager.waiting_tts_ && !manager.stream_stopped_);
            for (auto& queued_current : app.audio_service_.queued) assert(!queued_current());
            app.Drain();
            assert(stale_repeats == 0 && app.audio_service_.queued.empty());
            assert(app.audio_service_.resets == 1 && app.aborts == 1);
            assert(!app.local_alarm_speech_ && app.alarm_speech_cancelled_);
            assert(!tts.IsBusy() && !voice_count && !tts_count);
            assert(manager.alarms_.size() == 1 && manager.alarms_[0].id == 42); // Preserve future reminders.
        }
    }
    manager.state_ = AlarmState::SPEAKING;
    const auto token = ++manager.generation_;
    for (const char* phrase : {"不要停下", "我还不知道", "我知道了但是先别停", "十秒后停下来", "该吃饭了"}) {
        assert(!manager.HandleVoiceInput(phrase));
        assert(manager.IsActive() && manager.generation_ == token);
    }
    manager.state_ = AlarmState::IDLE;
    assert(!manager.HandleVoiceInput("我知道了")); // Ordinary conversation has no active alarm to stop.
    puts("PASS: real voice stop for custom/medicine/wakeup alarms, queued/in-progress/finished TTS, PCM invalidation, stale-repeat rejection, queue cleanup, future-alarm preservation and negative phrases");
}
'''


def extract(path, signature):
    source = path.read_text(encoding="utf-8")
    start = source.index(signature + " {")
    end = source.index("\n}\n", start) + 3
    line = source.count("\n", 0, start) + 1
    return f'\n#line {line} "{path.as_posix()}"\n' + source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=shutil.which("g++"))
    args = parser.parse_args()
    if not args.cxx:
        parser.error("Native g++ required")
    root = Path(__file__).resolve().parent.parent
    work = root / "build-emqx/alarm-voice-stop-tests"
    work.mkdir(parents=True, exist_ok=True)
    (work / "mocks.h").write_text(MOCKS, encoding="utf-8")
    (work / "sdkconfig.h").write_text("#pragma once\n#define CONFIG_ALARM_LOCAL_TTS_ENABLED 1\n")
    for name in ["assets.h", "esp_tts.h", "esp_tts_voice_template.h", "esp_log.h", "freertos/FreeRTOS.h", "freertos/task.h", "esp_timer.h"]:
        path = work / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#pragma once\n#include "mocks.h"\n')
    manager = root / "main/alarm_manager.cc"
    code = HARNESS
    for signature in ["AlarmManager& AlarmManager::GetInstance()", "void AlarmManager::StopLocked(const char* reason)",
                      "bool AlarmManager::HandleVoiceInput(const std::string& text)",
                      "bool AlarmManager::IsCurrent(uint32_t generation)", "bool AlarmManager::IsActive()"]:
        code += extract(manager, signature)
    code += extract(root / "main/application.cc", "void Application::StopAlarmSpeech()")
    code += '\n#line 1 "alarm_voice_stop_tests"\n' + TESTS
    source = work / "test.cc"
    source.write_text(code, encoding="utf-8")
    exe = work / "alarm_voice_stop_test.exe"
    subprocess.run([args.cxx, "-std=c++17", "-D_GLIBCXX_ASSERTIONS", "-finput-charset=UTF-8", "-fexec-charset=UTF-8",
                    "-I" + str(work), "-I" + str(root / "main/audio"), "-I" + str(root / "main"),
                    str(root / "main/audio/local_tts.cc"), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
