// SPDX-License-Identifier: MIT
// Expose the SteamOS control ABI to PipeWire without requiring Valve's DSP.
#include "../src/denoise/ladspa.h"
#include <algorithm>

extern "C" const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    static constexpr LADSPA_PortDescriptor ports[] = {
        kPortAudio | kPortInput, kPortAudio | kPortOutput, kPortControl | kPortInput, kPortControl | kPortInput};
    static const char* const names[] = {"Input", "Output", "VAD Threshold (%)", "VAD Grace Period (ms)"};
    static constexpr LADSPA_PortRangeHint hints[] = {{}, {}, {kHintBounded, 0, 99}, {kHintBounded, 0, 1000}};
    static const LADSPA_Descriptor filter = {
        1, "test_rnn", 0, "Native RNN fixture", "Swarmframe", "MIT", 4, ports, names, hints, nullptr,
        [](const LADSPA_Descriptor*, unsigned long) -> LADSPA_Handle { return new float*[4]{}; },
        [](LADSPA_Handle handle, unsigned long port, float* data) { static_cast<float**>(handle)[port] = data; },
        nullptr,
        [](LADSPA_Handle handle, unsigned long count) {
            auto** buffers = static_cast<float**>(handle);
            std::copy_n(buffers[0], count, buffers[1]);
        },
        nullptr, nullptr, nullptr,
        [](LADSPA_Handle handle) { delete[] static_cast<float**>(handle); }};
    return index == 0 ? &filter : nullptr;
}
