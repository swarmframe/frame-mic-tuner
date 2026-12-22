// SPDX-License-Identifier: MIT
#include "../ladspa.h"
#include "rnnoise.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

extern "C" const unsigned char frame_mic_xiphrnn_model[];

namespace {
constexpr unsigned long kSampleRate = 48000;
constexpr unsigned long kMaxSampleRate = 384000;
constexpr size_t kFrame = 480;
constexpr float kPcmScale = 32767.0f;
constexpr double kPi = 3.14159265358979323846;
// One frame to adapt arbitrary callback sizes, two frames inside RNNoise.
constexpr size_t kLatencySamples = 3 * kFrame;
enum Port { Input, Output, Latency, PortCount };
constexpr LADSPA_PortDescriptor kPorts[] = {kPortInput | kPortAudio, kPortOutput | kPortAudio, kPortOutput | kPortControl};
constexpr const char* kNames[] = {"Input", "Output", "latency"};
constexpr LADSPA_PortRangeHint kHints[PortCount] = {};

float normalized(float sample) {
    return std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
}

// Only used when the host does not resample to 48 kHz. The integer phase keeps
// the two conversions in sync regardless of how the host splits its buffers.
class Resampler {
public:
    static constexpr size_t kDelay = 15;

    Resampler(unsigned long inputRate, unsigned long outputRate) : inputRate_(inputRate), outputRate_(outputRate) {
        const double cutoff = 0.9 * std::min(1.0, static_cast<double>(outputRate) / inputRate);
        for (size_t phase = 0; phase < kPhases; ++phase) {
            auto& filter = coefficients_[phase];
            double sum = 0.0;
            for (size_t tap = 0; tap < filter.size(); ++tap) {
                const double offset = static_cast<double>(tap) - kDelay - static_cast<double>(phase) / kPhases;
                const double angle = kPi * offset * cutoff;
                const double window = 0.5 + 0.5 * std::cos(kPi * offset / (kTaps / 2));
                const double weight = cutoff * window * (angle == 0.0 ? 1.0 : std::sin(angle) / angle);
                filter[tap] = static_cast<float>(weight);
                sum += weight;
            }
            for (float& weight : filter) weight /= static_cast<float>(sum);
        }
    }

    void reset() {
        history_.fill(0.0f);
        head_ = 0;
        phase_ = 0;
    }

    template <typename Output>
    void push(float sample, Output output) {
        head_ = (head_ + kTaps - 1) % kTaps;
        history_[head_] = history_[head_ + kTaps] = sample;
        phase_ += outputRate_;
        while (phase_ >= inputRate_) {
            phase_ -= inputRate_;
            const auto& filter = coefficients_[(phase_ * kPhases) / outputRate_];
            float value = 0.0f;
            for (size_t i = 0; i < kTaps; ++i) value += filter[i] * history_[head_ + i];
            output(value);
        }
    }

private:
    static constexpr size_t kTaps = 32;
    static constexpr size_t kPhases = 128;
    unsigned long inputRate_;
    unsigned long outputRate_;
    std::array<std::array<float, kTaps>, kPhases> coefficients_;
    std::array<float, kTaps * 2> history_ {};
    size_t head_ = 0;
    unsigned long phase_ = 0;
};

struct RateAdapter {
    explicit RateAdapter(unsigned long rate)
        : input(rate, kSampleRate), output(kSampleRate, rate), prefill((rate + kSampleRate - 1) / kSampleRate),
          latency(std::round(prefill + Resampler::kDelay + (kLatencySamples + Resampler::kDelay) *
                             static_cast<double>(rate) / kSampleRate)) {}

    void reset() {
        input.reset();
        output.reset();
        pending.fill(0.0f);
        read = 0;
        write = prefill;
    }

    Resampler input;
    Resampler output;
    // The two conversions can lag by up to ceil(host rate / 48000) samples.
    // Prefill that many zeros to keep exactly one output per input sample.
    const size_t prefill;
    const float latency;
    std::array<float, kMaxSampleRate / kSampleRate * 2> pending {};
    size_t read = 0;
    size_t write = 0;
};

struct Instance {
    RNNModel* model = nullptr;
    DenoiseState* initial = nullptr;
    DenoiseState* state = nullptr;
    size_t stateSize = 0;
    std::array<float, kFrame> input {};
    std::array<float, kFrame> output {};
    std::unique_ptr<RateAdapter> adapter;
    size_t position = 0;
    float* ports[PortCount] = {};

    ~Instance() {
        std::free(state);
        std::free(initial);
        if (model) rnnoise_model_free(model);
    }

    bool prepare(unsigned long rate) {
        if (rnnoise_get_frame_size() != kFrame) return false;
        if (rate != kSampleRate) {
            adapter.reset(new (std::nothrow) RateAdapter(rate));
            if (!adapter) return false;
        }
        model = rnnoise_model_from_buffer(frame_mic_xiphrnn_model, FRAME_MIC_RNNOISE_MODEL_SIZE);
        if (!model) return false;
        stateSize = rnnoise_get_size();
        initial = static_cast<DenoiseState*>(std::malloc(stateSize));
        state = static_cast<DenoiseState*>(std::malloc(stateSize));
        if (!initial || !state || rnnoise_init(initial, model) != 0) return false;

        // Silence skips inference. Run a synthetic tone against the working state
        // to fault in the weights before processing audio, then discard its history.
        std::memcpy(state, initial, stateSize);
        std::array<float, kFrame> warmup;
        constexpr double kPhaseStep = 2.0 * kPi * 400.0 / kSampleRate;
        for (size_t i = 0; i < warmup.size(); ++i) {
            warmup[i] = static_cast<float>(std::sin(i * kPhaseStep)) * (0.1f * kPcmScale);
        }
        rnnoise_process_frame(state, output.data(), warmup.data());
        reset();
        return true;
    }

    void reset() {
        // The native state owns no pointers except references to read-only model weights.
        if (state) std::memcpy(state, initial, stateSize);
        position = 0;
        output.fill(0.0f);
        if (adapter) adapter->reset();
    }

    float processSample(float sample) {
        input[position] = sample * kPcmScale;
        const float result = output[position] / kPcmScale;
        if (++position == kFrame) {
            rnnoise_process_frame(state, output.data(), input.data());
            position = 0;
        }
        return result;
    }
};

LADSPA_Handle instantiate(const LADSPA_Descriptor*, unsigned long rate) {
    if (rate < 8000 || rate > kMaxSampleRate) return nullptr;
    auto* instance = new (std::nothrow) Instance;
    if (instance && !instance->prepare(rate)) {
        delete instance;
        return nullptr;
    }
    return instance;
}

void connectPort(LADSPA_Handle handle, unsigned long port, float* location) {
    if (port < PortCount) static_cast<Instance*>(handle)->ports[port] = location;
}

void activate(LADSPA_Handle handle) { static_cast<Instance*>(handle)->reset(); }

void run(LADSPA_Handle handle, unsigned long count) {
    auto& self = *static_cast<Instance*>(handle);
    if (self.ports[Latency]) *self.ports[Latency] = self.adapter ? self.adapter->latency : kLatencySamples;
    const float* input = self.ports[Input];
    float* output = self.ports[Output];
    if (!input || !output) return;
    if (!self.adapter) {
        for (unsigned long i = 0; i < count; ++i) output[i] = normalized(self.processSample(normalized(input[i])));
        return;
    }
    auto& adapter = *self.adapter;
    for (unsigned long i = 0; i < count; ++i) {
        adapter.input.push(normalized(input[i]), [&](float sample) {
            adapter.output.push(self.processSample(normalized(sample)), [&](float processed) {
                adapter.pending[adapter.write] = processed;
                adapter.write = (adapter.write + 1) % adapter.pending.size();
            });
        });
        output[i] = normalized(adapter.pending[adapter.read]);
        adapter.read = (adapter.read + 1) % adapter.pending.size();
    }
}

void cleanup(LADSPA_Handle handle) { delete static_cast<Instance*>(handle); }

const LADSPA_Descriptor kDescriptor = {
    0x46ad03, "frame_mic_xiphrnn", kHardRtCapable, "Frame Mic Tuner XiphRNN",
    "Swarmframe", "MIT and BSD-3-Clause", PortCount, kPorts, kNames, kHints,
    nullptr, instantiate, connectPort, activate, run, nullptr, nullptr, nullptr, cleanup,
};
}  // namespace

extern "C" __attribute__((visibility("default"))) const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    return index == 0 ? &kDescriptor : nullptr;
}
