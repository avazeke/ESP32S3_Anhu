#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <vector>

// Streaming interpolation for the 16 kHz, mono, signed-16-bit Chinese TTS output.
// Owns its output buffer; no external routine can write past a supplied capacity.
class PcmResampler {
public:
    explicit PcmResampler(uint32_t output_rate) : output_rate_(output_rate) {
        if (output_rate < 8000 || output_rate > 48000)
            throw std::invalid_argument("Unsupported reminder sample rate");
    }

    std::vector<int16_t> Process(const int16_t* samples, size_t count) {
        if (finished_ || count > 960 || (!samples && count))
            throw std::invalid_argument("Invalid reminder PCM block");
        std::vector<int16_t> output;
        output.reserve((count + 1) * output_rate_ / kInputRate + 2);
        for (size_t i = 0; i < count; ++i) {
            const int16_t sample = samples[i];
            if (!have_previous_) {
                output.push_back(sample);
                have_previous_ = true;
                phase_ = kInputRate;
            } else {
                // phase_ is the next output position, in output-rate ticks,
                // relative to the previous source sample. Preserve it across blocks.
                while (phase_ <= output_rate_) {
                    const int64_t delta = static_cast<int64_t>(sample) - previous_;
                    output.push_back(static_cast<int16_t>(previous_ + delta * phase_ / output_rate_));
                    phase_ += kInputRate;
                }
                phase_ -= output_rate_;
            }
            previous_ = sample;
        }
        return output;
    }

    std::vector<int16_t> Finish() {
        std::vector<int16_t> output;
        if (!finished_ && have_previous_) {
            // Hold the final source sample for the remainder of its sample interval.
            while (phase_ < output_rate_) {
                output.push_back(previous_);
                phase_ += kInputRate;
            }
        }
        finished_ = true;
        return output;
    }

private:
    static constexpr uint32_t kInputRate = 16000;
    const uint32_t output_rate_;
    uint32_t phase_ = 0;
    int16_t previous_ = 0;
    bool have_previous_ = false;
    bool finished_ = false;
};
