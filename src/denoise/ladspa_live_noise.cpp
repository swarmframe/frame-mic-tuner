// SPDX-License-Identifier: MIT
#include "ladspa.h"
#include "../live_noise.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <list>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace {

constexpr int kOff = 1;
constexpr int kValve = 2;
constexpr int kLegacy = 3;
constexpr int kFftV2 = 4;
constexpr int kXiph = 5;
constexpr int kExperimental = 6;
constexpr unsigned kBlock = 1024;
constexpr auto kNoPort = std::numeric_limits<unsigned long>::max();
static_assert(std::atomic<uint64_t>::is_always_lock_free);
std::atomic<uint64_t> request {0};
struct Switcher;
std::mutex instancesMutex;
std::list<Switcher*> instances;

enum Port : unsigned long {
    Input, Output, Vad, Grace, LegacyStrength, V2Strength, V3Strength, Latency, PortCount
};

struct Algorithm {
    void* library = nullptr;
    const LADSPA_Descriptor* descriptor = nullptr;
    LADSPA_Handle instance = nullptr;
    std::vector<float> controls;
    std::array<float, kBlock> input {}, output {};
    std::vector<float> delay;
    size_t cursor = 0;
    unsigned long strength = kNoPort, vad = kNoPort, grace = kNoPort, latency = kNoPort;
    float actualLatency = 0;

    ~Algorithm() {
        if (instance) {
            if (descriptor->deactivate) descriptor->deactivate(instance);
            descriptor->cleanup(instance);
        }
        if (library) dlclose(library);
    }

    bool load(const char* name, const char* label, unsigned long rate) {
        const char* directory = std::getenv("LADSPA_PATH");
        const std::string path = name[0] == '/' || !directory || !*directory
            ? name : std::string(directory) + "/" + name;
        library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library) return false;
        using Descriptor = const LADSPA_Descriptor* (*)(unsigned long);
        const auto describe = reinterpret_cast<Descriptor>(dlsym(library, "ladspa_descriptor"));
        if (!describe) return false;
        for (unsigned long index = 0; (descriptor = describe(index)); ++index) {
            if (std::string_view(descriptor->Label) == label) break;
        }
        if (!descriptor || !descriptor->instantiate || !descriptor->connect_port ||
            !descriptor->run || !descriptor->cleanup) return false;

        unsigned long inputPort = kNoPort, outputPort = kNoPort;
        controls.resize(descriptor->PortCount);
        for (unsigned long index = 0; index < descriptor->PortCount; ++index) {
            const auto type = descriptor->PortDescriptors[index];
            const std::string_view port = descriptor->PortNames[index];
            if (type & kPortAudio) {
                auto& audio = type & kPortInput ? inputPort : outputPort;
                if (audio != kNoPort) return false;
                audio = index;
            } else if (port == "Strength (dB)") {
                strength = index;
                controls[index] = 20;
            } else if (port == "VAD Threshold (%)") {
                vad = index;
                controls[index] = 23;
            } else if (port == "VAD Grace Period (ms)") {
                grace = index;
                controls[index] = 500;
            } else if (port == "NS enable") {
                controls[index] = 1;
            } else if (port == "latency" && (type & kPortOutput)) {
                latency = index;
            }
        }
        if (inputPort == kNoPort || outputPort == kNoPort) return false;
        instance = descriptor->instantiate(descriptor, rate);
        if (!instance) return false;
        for (unsigned long index = 0; index < descriptor->PortCount; ++index) {
            float* buffer = index == inputPort ? input.data() : index == outputPort ? output.data() : &controls[index];
            descriptor->connect_port(instance, index, buffer);
        }
        if (descriptor->activate) descriptor->activate(instance);
        if (latency != kNoPort && controls[latency] == 0.0f) descriptor->run(instance, 0);
        if (latency != kNoPort && std::isfinite(controls[latency]))
            actualLatency = std::clamp(controls[latency], 0.0f, static_cast<float>(rate / 4));
        return true;
    }

    void align(float latencyFrames) {
        delay.resize(static_cast<size_t>(std::lround(latencyFrames - actualLatency)));
    }

    void resetDelay() {
        std::fill(delay.begin(), delay.end(), 0.0f);
        cursor = 0;
    }

    bool process(const float* samples, unsigned count, bool passthrough) {
        if (instance) {
            std::transform(samples, samples + count, input.begin(), [](float sample) {
                return std::isfinite(sample) ? sample : 0.0f;
            });
            descriptor->run(instance, count);
        } else if (passthrough) {
            std::copy_n(samples, count, output.data());
        } else {
            return false;
        }
        if (!std::all_of(output.begin(), output.begin() + count, [](float sample) { return std::isfinite(sample); })) {
            resetDelay();
            return false;
        }
        if (delay.empty()) return true;
        for (unsigned index = 0; index < count; ++index) {
            std::swap(output[index], delay[cursor]);
            if (++cursor == delay.size()) cursor = 0;
        }
        return true;
    }
};

struct Switcher {
    std::array<Algorithm, kExperimental + 1> algorithms;
    std::array<float*, PortCount> ports {};
    std::atomic<uint64_t> status {0};
    std::atomic<uint64_t> processedFrames {0};
    unsigned available = 1U << kOff;
    int current = 0, candidate = 0, failed = 0;
    int standby = 0;
    LiveNoiseRequest selection;
    unsigned rate, fadeLength, fadePosition = 0, remaining = 0;
    unsigned standbyFrames = 0;
    unsigned retryFrames = 0;
    unsigned failedBackups = 0;
    float latency = 0;

    explicit Switcher(unsigned long sampleRate)
        : rate(static_cast<unsigned>(sampleRate)), fadeLength(std::max(1U, rate / 100)) {
        struct Library { const char* name; const char* label; };
        constexpr Library filters[] = {
            {"/usr/lib/ladspa/audiofilter.so", "noise_suppressor_mono"},
            {"frame-mic-denoise.so", "frame_mic_denoise"},
            {"frame-mic-fft-v2.so", "frame_mic_fft_v2"},
            {"frame-mic-xiphrnn.so", "frame_mic_xiphrnn"},
            {"frame-mic-fft-v3.so", "frame_mic_fft_v3"},
        };
        for (int mode = kValve; mode <= kExperimental; ++mode) {
            const auto& filter = filters[mode - kValve];
            auto& algorithm = algorithms[mode];
            if (algorithm.load(filter.name, filter.label, rate)) {
                available |= 1U << mode;
                latency = std::max(latency, algorithm.actualLatency);
            }
        }
        for (int mode = kOff; mode <= kExperimental; ++mode)
            if (has(mode)) algorithms[mode].align(latency);
        publish();
        const std::lock_guard lock(instancesMutex);
        instances.push_back(this);
    }

    ~Switcher() {
        const std::lock_guard lock(instancesMutex);
        instances.remove(this);
    }

    bool has(int mode) const { return mode >= kOff && mode <= kExperimental && (available & (1U << mode)); }

    int backupMode() const {
        for (const int mode : {kFftV2, kLegacy, kXiph, kValve, kExperimental}) {
            if (has(mode) && !(failedBackups & (1U << mode))) return mode;
        }
        return 0;
    }

    void publish() {
        const uint64_t state = available | (current << 8) | (failed << 12) |
            (static_cast<uint64_t>(selection.generation()) << 16);
        if (status.load(std::memory_order_relaxed) != state) status.store(state, std::memory_order_release);
    }

    void reset() {
        current = candidate = failed = standby = 0;
        selection = {};
        remaining = fadePosition = retryFrames = standbyFrames = 0;
        failedBackups = 0;
        for (auto& algorithm : algorithms) {
            if (algorithm.instance && algorithm.descriptor->activate) algorithm.descriptor->activate(algorithm.instance);
            algorithm.resetDelay();
        }
        if (ports[Latency]) *ports[Latency] = latency;
        publish();
    }

    unsigned warmupFrames(int mode) const {
        const unsigned warmFrames = mode == kOff ? 0 : mode == kFftV2 ? rate * 65 / 100 :
            mode == kExperimental ? rate * 5 / 4 : rate / 4;
        // The first frames out of the delay line still belong to the unready DSP.
        return warmFrames + static_cast<unsigned>(std::lround(latency));
    }

    void startCandidate(int mode) {
        candidate = mode;
        algorithms[mode].resetDelay();
        remaining = warmupFrames(mode);
    }

    void startFallback() {
        if (const int backup = backupMode()) {
            startCandidate(backup);
        } else {
            if (current == kOff) current = 0;
            if (failedBackups) {
                // Give transient failures time to clear before trying the list again.
                failedBackups = 0;
                retryFrames = rate * 2;
            }
        }
    }

    void retryAfterFailure(int mode, unsigned delay) {
        failed = selection.mode();
        failedBackups |= 1U << mode;
        if (has(failed)) {
            retryFrames = delay;
        }
        // Try another denoiser immediately if the failed one left no processed
        // route. Retry the preferred mode once the backup is serving audio.
        if (failed != kOff && current <= kOff) startFallback();
    }

    void select(LiveNoiseRequest next) {
        if (next.value == selection.value) return;
        const int mode = next.mode();
        // Finish an audible fade before starting another, unless it would keep
        // sending unfiltered audio after the user enabled noise suppression.
        if (fadePosition && mode && current != kOff && candidate != kOff) return;
        selection = next;
        candidate = failed = 0;
        remaining = fadePosition = retryFrames = 0;
        failedBackups = 0;
        if (!mode) {
            current = standby = 0;
            return;
        }
        if (mode == kOff) {
            if (!current && !standby) {
                standby = backupMode();
                if (standby) {
                    algorithms[standby].resetDelay();
                    standbyFrames = warmupFrames(standby);
                }
            }
        } else if (standby) {
            // A ready standby can take over immediately. While it is cold,
            // retain the outgoing Off route until the normal handoff.
            if (standbyFrames == 0) {
                current = standby;
            } else if (mode == standby) {
                candidate = mode;
                remaining = standbyFrames;
            }
            standby = 0;
        }
        if (!has(mode)) {
            failed = mode;
            // Persisted modes can outlive a library or a system update.
            // Only a confirmed missing filter takes this cold-start path.
            if (current <= kOff) startFallback();
        } else if (mode != current && !candidate) {
            startCandidate(mode);
        }
    }

    bool process(int mode, const float* input, unsigned count) {
        auto& algo = algorithms[mode];
        const auto setControl = [&](unsigned long index, Port port, float maximum) {
            if (index != kNoPort && ports[port] && std::isfinite(*ports[port]))
                algo.controls[index] = std::clamp(*ports[port], 0.0f, maximum);
        };
        if (algo.strength != kNoPort) {
            const Port port = mode == kLegacy ? LegacyStrength : mode == kExperimental ? V3Strength : V2Strength;
            setControl(algo.strength, port, 40.0f);
        }
        setControl(algo.vad, Vad, 100.0f);
        setControl(algo.grace, Grace, 2000.0f);
        return algo.process(input, count, mode == kOff);
    }

    void run(unsigned long frames) {
        if (!ports[Input] || !ports[Output]) return;
        for (unsigned long offset = 0; offset < frames;) {
            const auto count = static_cast<unsigned>(std::min<unsigned long>(kBlock, frames - offset));
            select({request.load(std::memory_order_acquire)});
            if (retryFrames && !candidate) {
                retryFrames -= std::min(retryFrames, count);
                if (!retryFrames) {
                    failedBackups = 0;
                    if (has(selection.mode())) startCandidate(selection.mode());
                    else startFallback();
                }
            }
            auto* output = ports[Output] + offset;
            const auto* input = ports[Input] + offset;
            if (standby) {
                if (process(standby, input, count)) standbyFrames -= std::min(standbyFrames, count);
                else standbyFrames = warmupFrames(standby);
            }
            const int previous = current;
            const bool currentValid = current && process(current, input, count);
            const bool candidateValid = candidate && process(candidate, input, count);
            if (currentValid) {
                std::copy_n(algorithms[current].output.data(), count, output);
            } else {
                if (previous) failedBackups |= 1U << previous;
                current = 0;
                std::fill_n(output, count, 0.0f);
            }
            if (candidate) {
                if (candidateValid) {
                    blend(output, count);
                } else {
                    const int rejected = candidate;
                    candidate = 0;
                    fadePosition = 0;
                    retryAfterFailure(rejected, rate * 2);
                }
            } else if (previous && !current) {
                retryAfterFailure(previous, rate / 4);
            }
            publish();
            offset += count;
        }
        processedFrames.fetch_add(frames, std::memory_order_relaxed);
    }

    void blend(float* output, unsigned count) {
        const auto& next = algorithms[candidate].output;
        const auto warm = std::min(remaining, count);
        remaining -= warm;
        if (warm == count) return;
        if (!current) fadePosition = fadeLength;
        for (unsigned index = warm; index < count; ++index) {
            if (fadePosition == fadeLength) {
                output[index] = next[index];
                continue;
            }
            const float mix = static_cast<float>(std::min(++fadePosition, fadeLength)) / fadeLength;
            output[index] = (1.0f - mix) * output[index] + mix * next[index];
        }
        if (fadePosition >= fadeLength) {
            if (candidate == kOff && current > kOff) {
                standby = current;
                standbyFrames = 0;
            }
            current = candidate;
            candidate = 0;
            fadePosition = 0;
            if (current == selection.mode()) {
                failed = 0;
                retryFrames = failedBackups = 0;
            }
        }
    }
};

constexpr int audioIn = kPortAudio | kPortInput, audioOut = kPortAudio | kPortOutput;
constexpr int controlIn = kPortControl | kPortInput, controlOut = kPortControl | kPortOutput;
const LADSPA_PortDescriptor kPorts[] = {audioIn, audioOut, controlIn, controlIn, controlIn, controlIn, controlIn, controlOut};
const char* const kNames[] = {"Input", "Output", "VAD Threshold (%)", "VAD Grace Period (ms)",
                             "Legacy Strength (dB)", "FFT-v2 Strength (dB)", "FFT-Experimental Strength (dB)", "latency"};
const LADSPA_PortRangeHint kHints[] = {{}, {}, {kHintBounded, 0, 100}, {kHintBounded, 0, 2000},
    {kHintBounded | kHintDefaultMiddle, 0, 40}, {kHintBounded | kHintDefaultMiddle, 0, 40},
    {kHintBounded | kHintDefaultMiddle, 0, 40}, {}};
const LADSPA_Descriptor kDescriptor = {
    0x46ad05, "frame_mic_live_noise", kHardRtCapable, "Frame Mic Tuner live noise suppression",
    "Swarmframe", "MIT", PortCount, kPorts, kNames, kHints, nullptr,
    [](const LADSPA_Descriptor*, unsigned long rate) -> LADSPA_Handle {
        if (rate < 8000 || rate > 384000) return nullptr;
        try { return new Switcher(rate); } catch (const std::bad_alloc&) { return nullptr; }
    },
    [](LADSPA_Handle handle, unsigned long port, float* data) {
        if (port < PortCount) static_cast<Switcher*>(handle)->ports[port] = data;
    },
    [](LADSPA_Handle handle) { static_cast<Switcher*>(handle)->reset(); },
    [](LADSPA_Handle handle, unsigned long frames) { static_cast<Switcher*>(handle)->run(frames); },
    nullptr, nullptr, nullptr,
    [](LADSPA_Handle handle) { delete static_cast<Switcher*>(handle); },
};

}  // namespace

extern "C" __attribute__((visibility("default"))) const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    return index == 0 ? &kDescriptor : nullptr;
}

extern "C" __attribute__((visibility("default"))) uint64_t frame_mic_live_noise_v2(uint64_t selection, uint64_t* frames) {
    request.store(selection, std::memory_order_release);
    // A graph replacement can briefly leave two instances alive. Only the
    // primary drives readback until it is destroyed. Audio callbacks use no lock.
    const std::lock_guard lock(instancesMutex);
    if (frames) *frames = instances.empty() ? 0 : instances.front()->processedFrames.load(std::memory_order_relaxed);
    return instances.empty() ? 0 : instances.front()->status.load(std::memory_order_acquire);
}
