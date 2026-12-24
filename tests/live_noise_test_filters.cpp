#include "../src/denoise/ladspa.h"

#include <algorithm>
#include <limits>

namespace {

unsigned instances = 0;
unsigned peak = 0;

struct Filter {
    float* input;
    float* output;
    float minimumInput;
};

constexpr LADSPA_PortDescriptor ports[] = {kPortAudio | kPortInput, kPortAudio | kPortOutput};
const char* const names[] = {"Input", "Output"};
constexpr LADSPA_PortRangeHint hints[] = {{}, {}};

LADSPA_Descriptor descriptor(unsigned long id, const char* label) {
    return {id, label, 0, "Live noise test filter", "Swarmframe", "MIT", 2, ports, names, hints, nullptr,
        [](const LADSPA_Descriptor* descriptor, unsigned long) -> LADSPA_Handle {
            auto* filter = new Filter{nullptr, nullptr, descriptor->UniqueID == 1 ? 0.0f : -0.5f};
            peak = std::max(peak, ++instances);
            return filter;
        },
        [](LADSPA_Handle handle, unsigned long port, float* data) {
            auto& filter = *static_cast<Filter*>(handle);
            (port == 0 ? filter.input : filter.output) = data;
        },
        nullptr,
        [](LADSPA_Handle handle, unsigned long count) {
            const auto& filter = *static_cast<Filter*>(handle);
            for (unsigned long i = 0; i < count; ++i) {
                const float sample = filter.input[i];
                if (sample < filter.minimumInput) filter.output[i] = std::numeric_limits<float>::quiet_NaN();
                else if (filter.minimumInput == 0.0f && (sample == 0.25f || sample == 0.375f)) filter.output[i] = 0.0f;
                else filter.output[i] = sample * 0.25f;
            }
        },
        nullptr, nullptr, nullptr,
        [](LADSPA_Handle handle) {
            delete static_cast<Filter*>(handle);
            --instances;
        }};
}

}  // namespace

extern "C" unsigned frame_mic_test_instances(unsigned* maximum) {
    *maximum = peak;
    return instances;
}

extern "C" const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    static const auto fftV2 = descriptor(1, "frame_mic_fft_v2");
    static const auto legacy = descriptor(2, "frame_mic_denoise");
    if (index == 0) return &fftV2;
    if (index == 1) return &legacy;
    return nullptr;
}
