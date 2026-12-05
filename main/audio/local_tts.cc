#include "local_tts.h"
#include <sdkconfig.h>
#include <esp_log.h>

#ifdef CONFIG_ALARM_LOCAL_TTS_ENABLED
#include "assets.h"
#include <esp_tts.h>
#include <esp_tts_voice_template.h>
#include "pcm_resampler.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>
#endif

namespace {
constexpr char kTag[] = "LocalTts";
constexpr char kVoiceAsset[] = "tts_voice.dat";
}

LocalTts& LocalTts::GetInstance() {
    static auto* instance = new LocalTts;
    return *instance;
}

bool LocalTts::IsAvailable() {
#ifdef CONFIG_ALARM_LOCAL_TTS_ENABLED
    void* data = nullptr;
    size_t size = 0;
    if (Assets::GetInstance().GetAssetData(kVoiceAsset, data, size) && size >= 1024 &&
        reinterpret_cast<uintptr_t>(data) % 4 == 0) return true;
    ESP_LOGE(kTag, "Missing/unaligned tts_voice.dat; flash the generated assets with idf.py -B build-emqx flash");
#else
    ESP_LOGE(kTag, "Enable ALARM_LOCAL_TTS_ENABLED for local Chinese reminders");
#endif
    return false;
}

void LocalTts::Cancel() {
    generation_.fetch_add(1);
}

#ifdef CONFIG_ALARM_LOCAL_TTS_ENABLED
struct LocalTts::Request {
    LocalTts* owner;
    std::string text;
    int output_rate;
    uint32_t generation;
    PcmSink sink;
    Finished finished;
};
#endif

bool LocalTts::Speak(const std::string& text, int output_sample_rate, PcmSink sink, Finished finished) {
#ifdef CONFIG_ALARM_LOCAL_TTS_ENABLED
    if (text.empty() || text.size() > 128 || output_sample_rate < 8000 || output_sample_rate > 48000 ||
        !sink || !finished || !IsAvailable()) return false;
    bool expected = false;
    if (!busy_.compare_exchange_strong(expected, true)) return false;
    Request* request = nullptr;
    try {
        request = new Request{this, text, output_sample_rate, generation_.fetch_add(1) + 1,
                              std::move(sink), std::move(finished)};
    } catch (...) {
        busy_.store(false);
        return false;
    }
    if (xTaskCreate([](void* arg) {
            {
                std::unique_ptr<Request> request(static_cast<Request*>(arg));
                request->owner->Run(*request);
            }
            vTaskDelete(nullptr);
        }, "local_tts", 8192, request, 4, nullptr) != pdPASS) {
        delete request;
        busy_.store(false);
        return false;
    }
    return true;
#else
    (void)text; (void)output_sample_rate; (void)sink; (void)finished;
    return false;
#endif
}

#ifdef CONFIG_ALARM_LOCAL_TTS_ENABLED
void LocalTts::Run(Request& request) {
    const IsCurrent current = [this, token = request.generation] { return generation_.load() == token; };
    esp_tts_voice_t* voice = nullptr;
    esp_tts_handle_t tts = nullptr;
    bool success = false;
    try {
        PcmResampler resampler(request.output_rate);
        void* data = nullptr;
        size_t size = 0;
        if (!Assets::GetInstance().GetAssetData(kVoiceAsset, data, size) || !current())
            throw std::runtime_error("Voice asset unavailable or request cancelled");
        voice = esp_tts_voice_set_init(&esp_tts_voice_template, data);
        if (!voice || voice->sample_rate != 16000) throw std::runtime_error("Cannot initialize Chinese voice");
        tts = esp_tts_create(voice);
        if (!tts || !esp_tts_parse_chinese(tts, request.text.c_str()))
            throw std::runtime_error("Cannot synthesize reminder text");
        ESP_LOGI(kTag, "Speaking locally: %s", request.text.c_str());
        bool emitted = false;
        while (current()) {
            int length = 0;
            const short* data = esp_tts_stream_play(tts, &length, 2);
            if (length <= 0) {
                auto tail = resampler.Finish();
                if (!tail.empty() && !request.sink(std::move(tail), current))
                    throw std::runtime_error("Reminder playback cancelled or stopped");
                success = emitted;
                break;
            }
            if (!data) throw std::runtime_error("TTS returned no PCM data");
            // Bound queued audio and stop latency to at most one 60 ms output chunk.
            for (int offset = 0; offset < length && current(); offset += 960) {
                const auto count = static_cast<uint32_t>(std::min(960, length - offset));
                auto pcm = resampler.Process(data + offset, count);
                if (!pcm.empty()) {
                    if (!request.sink(std::move(pcm), current))
                        throw std::runtime_error("Reminder playback cancelled or stopped");
                    emitted = true;
                }
            }
        }
    } catch (const std::exception& e) {
        if (current()) ESP_LOGE(kTag, "%s", e.what());
    }
    if (tts) esp_tts_destroy(tts);
    if (voice) esp_tts_voice_set_free(voice);
    busy_.store(false);
    if (current()) request.finished(success);
}
#endif
