#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// One bounded, cancellable utterance at a time. Synthesis runs off the main task.
class LocalTts {
public:
    using IsCurrent = std::function<bool()>;
    using PcmSink = std::function<bool(std::vector<int16_t>&&, const IsCurrent&)>;
    using Finished = std::function<void(bool)>;

    static LocalTts& GetInstance();
    bool IsAvailable();
    bool Speak(const std::string& text, int output_sample_rate, PcmSink sink, Finished finished);
    void Cancel();
    bool IsBusy() const { return busy_.load(); }

private:
    struct Request;
    void Run(Request& request);
    std::atomic<uint32_t> generation_{0};
    std::atomic<bool> busy_{false};
};
