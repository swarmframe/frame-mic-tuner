// SPDX-License-Identifier: MIT
#include "../ladspa.h"
#include "spectral_denoiser.h"

#include <new>

namespace {

enum Port : unsigned long { kInput = 0, kOutput = 1, kStrength = 2, kLatency = 3, kPortCount = 4 };

const LADSPA_PortDescriptor kPortDescriptors[kPortCount] = {
    kPortInput | kPortAudio,
    kPortOutput | kPortAudio,
    kPortInput | kPortControl,
    kPortOutput | kPortControl,
};
const char* const kPortNames[kPortCount] = {"Input", "Output", "Strength (dB)", "latency"};
const LADSPA_PortRangeHint kPortHints[kPortCount] = {
    {0, 0.0f, 0.0f},
    {0, 0.0f, 0.0f},
    // 既定は真ん中（20 dB）
    {kHintBounded | kHintDefaultMiddle, 0.0f, 40.0f},
    {0, 0.0f, 0.0f},
};

/** プラグインの 1 個ぶん（filter-chain のノードごとに作られる） */
struct Instance {
    explicit Instance(unsigned long rate) : denoiser(rate) {}
    SpectralDenoiserV3 denoiser;
    LADSPA_Data* ports[kPortCount] = {};
};

LADSPA_Handle instantiate(const LADSPA_Descriptor*, unsigned long sampleRate) {
    return new (std::nothrow) Instance(sampleRate);
}

void connectPort(LADSPA_Handle handle, unsigned long port, LADSPA_Data* location) {
    if (port < kPortCount) static_cast<Instance*>(handle)->ports[port] = location;
}

void activate(LADSPA_Handle handle) {
    auto* self = static_cast<Instance*>(handle);
    self->denoiser.reset();
    // PipeWire reads the latency control as soon as activation returns.
    if (self->ports[kLatency] != nullptr) *self->ports[kLatency] = static_cast<float>(self->denoiser.latency());
}

void run(LADSPA_Handle handle, unsigned long sampleCount) {
    auto* self = static_cast<Instance*>(handle);
    if (self->ports[kStrength] != nullptr) {
        self->denoiser.setStrengthDb(*self->ports[kStrength]);
    }
    if (self->ports[kLatency] != nullptr) *self->ports[kLatency] = static_cast<float>(self->denoiser.latency());
    if (self->ports[kInput] == nullptr || self->ports[kOutput] == nullptr) return;
    self->denoiser.process(self->ports[kInput], self->ports[kOutput], sampleCount);
}

void cleanup(LADSPA_Handle handle) {
    delete static_cast<Instance*>(handle);
}

const LADSPA_Descriptor kDescriptor = {
    0x46ad04,  // UniqueID（公開の ID 登録はしていない。ラベルで探されるので重なっても困らない）
    "frame_mic_fft_v3",
    kHardRtCapable,
    "Frame Mic Tuner FFT-Experimental",
    "Swarmframe",
    "MIT",
    kPortCount,
    kPortDescriptors,
    kPortNames,
    kPortHints,
    nullptr,
    instantiate,
    connectPort,
    activate,
    run,
    nullptr,
    nullptr,
    nullptr,
    cleanup,
};

}  // namespace

extern "C" __attribute__((visibility("default"))) const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    return index == 0 ? &kDescriptor : nullptr;
}
