"""Native regression tests for local TTS streaming and voice-asset packing.

Runs the production local_tts.cc and PCM resampler with mocked ESP-SR/RTOS calls.
Actual pronunciation and I2S output still need verification on the device.
"""

import argparse
import importlib.util
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


MOCKS = r'''
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <utility>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define pdPASS 1
inline bool voice_available = true, parse_ok = true, create_task_ok = true;
inline int voice_count = 0, tts_count = 0;
inline std::string parsed_text;
alignas(4) inline uint8_t voice_data[2048]{};
class Assets {
public:
    static Assets& GetInstance() { static Assets a; return a; }
    bool GetAssetData(const std::string& name, void*& ptr, size_t& size) {
        assert(name == "tts_voice.dat");
        ptr = voice_data; size = sizeof(voice_data); return voice_available;
    }
};
struct Task { void (*run)(void*); void* arg; };
inline std::vector<Task> tasks;
inline int xTaskCreate(void (*run)(void*), const char*, unsigned stack, void* arg, unsigned priority, void*) {
    assert(stack >= 8192 && priority < 10);
    if (!create_task_ok) return 0;
    tasks.push_back({run, arg}); return pdPASS;
}
inline void vTaskDelete(void*) {}
inline void run_task() {
    assert(!tasks.empty()); auto task = tasks.front(); tasks.erase(tasks.begin()); task.run(task.arg);
}
struct esp_tts_voice_t { int sample_rate; };
inline const esp_tts_voice_t esp_tts_voice_template{16000};
inline esp_tts_voice_t* esp_tts_voice_set_init(const esp_tts_voice_t*, void*) {
    ++voice_count; return new esp_tts_voice_t{16000};
}
inline void esp_tts_voice_set_free(esp_tts_voice_t* v) { --voice_count; delete v; }
struct Engine { int step = 0; };
using esp_tts_handle_t = Engine*;
inline Engine* esp_tts_create(esp_tts_voice_t*) { ++tts_count; return new Engine; }
inline int esp_tts_parse_chinese(Engine*, const char* text) { parsed_text = text; return parse_ok; }
inline short* esp_tts_stream_play(Engine* e, int* length, unsigned speed) {
    assert(speed <= 5); static short pcm[1920]{};
    for (int i = 0; i < 1920; ++i) pcm[i] = (i % 2) ? 32767 : -32768;
    *length = e->step++ == 0 ? 1920 : 0; return pcm;
}
inline void esp_tts_destroy(Engine* e) { --tts_count; delete e; }
'''

TEST = r'''
#include "mocks.h"
#include "local_tts.h"
#include "pcm_resampler.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

std::vector<int16_t> convert(const std::vector<int16_t>& source, uint32_t rate, size_t block) {
    PcmResampler resampler(rate);
    std::vector<int16_t> output;
    for (size_t i = 0; i < source.size(); i += block) {
        auto pcm = resampler.Process(source.data() + i, std::min(block, source.size() - i));
        assert(pcm.size() <= 2880); // No block can exceed 60 ms at the highest supported rate.
        output.insert(output.end(), pcm.begin(), pcm.end());
    }
    auto tail = resampler.Finish(); output.insert(output.end(), tail.begin(), tail.end());
    assert(resampler.Finish().empty());
    return output;
}

void test_resampler() {
    assert(convert({0,300,600}, 24000, 1) == std::vector<int16_t>({0,200,400,600,600}));
    assert(convert({-32768,32767}, 24000, 1) == std::vector<int16_t>({-32768,10922,32767}));
    std::vector<int16_t> source(5131);
    uint32_t random = 7;
    for (auto& value : source) { random = random * 1664525u + 1013904223u; value = static_cast<int16_t>(random >> 16); }
    for (uint32_t rate : {8000,16000,24000,32000,44100,48000}) {
        for (size_t length : {0,1,2,3,31,511,512,959,960,961,5131}) {
            const std::vector<int16_t> input(source.begin(), source.begin() + length);
            auto expected = convert(input, rate, 960);
            assert(expected.size() == (length * rate + 15999) / 16000);
            for (size_t block : {1,3,31,127,511,512,959}) assert(convert(input, rate, block) == expected);
            for (size_t i = 0; i < expected.size(); ++i) {
                // Independent time-domain interpolation reference, including a held final sample.
                const double position = double(i) * 16000 / rate;
                const size_t left = std::min(size_t(position), length - 1);
                const size_t right = std::min(left + 1, length - 1);
                const double value = input[left] + (double(input[right]) - input[left]) * (position - left);
                assert(std::abs(double(expected[i]) - value) <= 1.01);
            }
            if (rate == 16000) assert(expected == input);
        }
    }
    PcmResampler resampler(24000);
    bool rejected = false;
    try { resampler.Process(source.data(), 961); } catch (const std::invalid_argument&) { rejected = true; }
    assert(rejected);
    puts("PASS: actual resampler sample values, full-scale PCM, fractional rates, irregular block boundaries, duration, identity conversion and block-size bounds");
}

int main() {
    test_resampler();
    auto& tts = LocalTts::GetInstance();
    int completions = 0;
    bool success = false;
    std::vector<LocalTts::IsCurrent> queued;
    std::vector<size_t> lengths;
    auto done = [&](bool ok) { ++completions; success = ok; };
    auto sink = [&](std::vector<int16_t>&& pcm, const LocalTts::IsCurrent& current) {
        assert(current()); lengths.push_back(pcm.size()); queued.push_back(current); return true;
    };
    voice_available = false;
    assert(!tts.IsAvailable() && !tts.Speak("吃饭", 24000, sink, done));
    voice_available = true;
    assert(!tts.Speak("", 24000, sink, done));
    assert(!tts.Speak(std::string(129, 'a'), 24000, sink, done));
    assert(!tts.Speak("吃饭", 0, sink, done));

    create_task_ok = false;
    assert(!tts.Speak("吃饭", 24000, sink, done) && !tts.IsBusy());
    create_task_ok = true;
    assert(tts.Speak("吃饭", 24000, sink, done) && tts.IsBusy());
    assert(!tts.Speak("另一个提醒", 24000, sink, done));
    run_task();
    assert(parsed_text == "吃饭" && completions == 1 && success && !tts.IsBusy());
    assert(lengths == std::vector<size_t>({1439,1440,1})); // 16 -> 24 kHz, including the final held sample.
    assert(!voice_count && !tts_count);
    tts.Cancel();
    for (auto& current : queued) assert(!current()); // Already queued audio is invalidated too.

    lengths.clear(); queued.clear();
    assert(tts.Speak("该吃药了", 16000, sink, done));
    run_task();
    assert(parsed_text == "该吃药了" && success && completions == 2);
    assert(lengths == std::vector<size_t>({960, 960}));

    lengths.clear();
    assert(tts.Speak("取消排队中的提醒", 24000, sink, done));
    tts.Cancel(); run_task();
    assert(lengths.empty() && completions == 2 && !tts.IsBusy());

    assert(tts.Speak("合成中停止", 24000,
        [&](std::vector<int16_t>&&, const LocalTts::IsCurrent& current) {
            queued.push_back(current); tts.Cancel(); return true;
        }, done));
    run_task();
    assert(!queued.back()() && completions == 2 && !tts.IsBusy());
    assert(!voice_count && !tts_count);

    parse_ok = false;
    assert(tts.Speak("无法解析", 24000, sink, done)); run_task();
    assert(completions == 3 && !success && !voice_count && !tts_count);
    parse_ok = true;
    assert(tts.Speak("输出已停止", 24000,
        [](std::vector<int16_t>&&, const LocalTts::IsCurrent&) { return false; }, done));
    run_task();
    assert(completions == 4 && !success && !voice_count && !tts_count);
    puts("PASS: Chinese text, real 16/24 kHz PCM conversion, overlap rejection, cancellation before/during synthesis, queued-audio invalidation, task/parser/output failures and resource cleanup");
}
'''


def test_assets(root, work):
    spec = importlib.util.spec_from_file_location("build_assets", root / "scripts/build_default_assets.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    voice = root / "managed_components/espressif__esp-sr/esp-tts/esp_tts_chinese/esp_tts_voice_data_xiaole.dat"
    with tempfile.TemporaryDirectory(dir=work) as temp:
        temp = Path(temp)
        for prefix_length in range(4):
            assets = temp / str(prefix_length)
            assets.mkdir()
            (assets / "before.bin").write_bytes(b'a' * prefix_length)
            shutil.copyfile(voice, assets / "tts_voice.dat")
            output = temp / f"packed{prefix_length}.bin"
            module.pack_assets_simple(str(assets), str(temp / "include"), str(output), "assets")
            data = output.read_bytes()
            count, checksum, length = struct.unpack_from("<III", data)
            assert length == len(data) - 12 and checksum == module.compute_checksum(data[12:])
            found = False
            for i in range(count):
                name, size, offset, _, _ = struct.unpack_from("<32sIIHH", data, 12 + i * 44)
                if name.rstrip(b'\0') == b'tts_voice.dat':
                    start = 12 + count * 44 + offset
                    assert data[start:start + 2] == b'ZZ' and (start + 2) % 4 == 0
                    assert data[start + 2:start + 2 + size] == voice.read_bytes()
                    found = True
            assert found
    print("PASS: real voice asset preserved, four alignment cases, asset checksum and header")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cxx", default=shutil.which("g++"))
    args = parser.parse_args()
    if not args.cxx:
        parser.error("Native g++ required; specify --cxx if needed")
    root = Path(__file__).resolve().parent.parent
    work = root / "build-emqx/local-tts-tests"
    work.mkdir(parents=True, exist_ok=True)
    (work / "mocks.h").write_text(MOCKS, encoding="utf-8")
    (work / "test.cc").write_text(TEST, encoding="utf-8")
    (work / "sdkconfig.h").write_text("#pragma once\n#ifndef TEST_LOCAL_TTS_DISABLED\n#define CONFIG_ALARM_LOCAL_TTS_ENABLED 1\n#endif\n")
    for name in ["assets.h", "esp_tts.h", "esp_tts_voice_template.h", "esp_log.h", "freertos/FreeRTOS.h", "freertos/task.h"]:
        target = work / name
        target.parent.mkdir(exist_ok=True, parents=True)
        target.write_text('#pragma once\n#include "mocks.h"\n')
    base = [args.cxx, "-std=c++17", "-D_GLIBCXX_ASSERTIONS", "-finput-charset=UTF-8", "-fexec-charset=UTF-8", "-I" + str(work), "-I" + str(root / "main/audio")]
    executable = work / "local_tts_test.exe"
    subprocess.run(base + [str(root / "main/audio/local_tts.cc"), str(work / "test.cc"), "-o", str(executable)], check=True)
    subprocess.run([str(executable)], check=True)
    subprocess.run(base + ["-DTEST_LOCAL_TTS_DISABLED", "-c", str(root / "main/audio/local_tts.cc"), "-o", str(work / "disabled.o")], check=True)
    print("PASS: local TTS disabled compilation")
    test_assets(root, work)


if __name__ == "__main__":
    main()
