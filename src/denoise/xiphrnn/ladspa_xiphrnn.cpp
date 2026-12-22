// SPDX-License-Identifier: MIT
#include "../ladspa.h"
#include "rnnoise.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>

extern "C" const unsigned char frame_mic_xiphrnn_model[];

namespace {
constexpr unsigned long kSampleRate = 48000;
constexpr size_t kFrame = 480;
constexpr float kPcmScale = 32767.0f;
// One frame to adapt arbitrary callback sizes, two frames inside RNNoise.
constexpr float kLatencySamples = 3 * kFrame;
enum Port { Input, Output, Latency, PortCount };
constexpr LADSPA_PortDescriptor kPorts[] = {kPortInput | kPortAudio, kPortOutput | kPortAudio, kPortOutput | kPortControl};
constexpr const char* kNames[] = {"Input", "Output", "latency"};
constexpr LADSPA_PortRangeHint kHints[PortCount] = {};

float normalized(float sample) {
    return std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
}

struct Instance {
    RNNModel* model = nullptr;
    DenoiseState* initial = nullptr;
    DenoiseState* state = nullptr;
    size_t stateSize = 0;
    std::array<float, kFrame> input {};
    std::array<float, kFrame> output {};
    size_t position = 0;
    float* ports[PortCount] = {};

    ~Instance() {
        std::free(state);
        std::free(initial);
        if (model) rnnoise_model_free(model);
    }

    bool prepare() {
        if (rnnoise_get_frame_size() != kFrame) return false;
        model = rnnoise_model_from_buffer(frame_mic_xiphrnn_model, FRAME_MIC_RNNOISE_MODEL_SIZE);
        if (!model) return false;
        stateSize = rnnoise_get_size();
        initial = static_cast<DenoiseState*>(std::malloc(stateSize));
        state = static_cast<DenoiseState*>(std::malloc(stateSize));
        if (!initial || !state || rnnoise_init(initial, model) != 0) return false;
        rnnoise_process_frame(initial, output.data(), input.data());
        reset();
        return true;
    }

    void reset() {
        // The native state owns no pointers except references to read-only model weights.
        if (state) std::memcpy(state, initial, stateSize);
        position = 0;
        output.fill(0.0f);
    }
};

LADSPA_Handle instantiate(const LADSPA_Descriptor*, unsigned long rate) {
    auto* instance = new (std::nothrow) Instance;
    // PipeWire is configured to convert to 48 kHz. Preserve audio if a host
    // still invokes the plugin at a rate that the model cannot process.
    if (instance && rate == kSampleRate && !instance->prepare()) {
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
    if (self.ports[Latency]) *self.ports[Latency] = self.state ? kLatencySamples : 0;
    const float* input = self.ports[Input];
    float* output = self.ports[Output];
    if (!input || !output) return;
    if (!self.state) {
        std::memmove(output, input, count * sizeof(float));
        return;
    }
    for (unsigned long i = 0; i < count; ++i) {
        self.input[self.position] = normalized(input[i]) * kPcmScale;
        output[i] = normalized(self.output[self.position] / kPcmScale);
        if (++self.position == kFrame) {
            rnnoise_process_frame(self.state, self.output.data(), self.input.data());
            self.position = 0;
        }
    }
}

void cleanup(LADSPA_Handle handle) { delete static_cast<Instance*>(handle); }

const LADSPA_Descriptor kDescriptor = {
    0x46ad03, "frame_mic_xiphrnn", kHardRtCapable, "Frame Mic Tuner XiphRNN",
    "sasaken@", "MIT and BSD-3-Clause", PortCount, kPorts, kNames, kHints,
    nullptr, instantiate, connectPort, activate, run, nullptr, nullptr, nullptr, cleanup,
};
}  // namespace

extern "C" __attribute__((visibility("default"))) const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    return index == 0 ? &kDescriptor : nullptr;
}
