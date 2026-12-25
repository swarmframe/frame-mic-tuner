// SPDX-License-Identifier: MIT
#include "ladspa.h"
#include "../live_noise.h"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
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
constexpr unsigned kGraphTagShift = 48;
constexpr uint64_t kStateMask = (uint64_t{1} << kGraphTagShift) - 1;
static_assert(std::atomic<uint64_t>::is_always_lock_free);
std::atomic<uint64_t> request {0};
struct Switcher;
std::mutex instancesMutex;
std::list<Switcher*> instances;
uint64_t heartbeat = 0;

enum Port : unsigned long {
    Input, Output, Vad, Grace, LegacyStrength, V2Strength, V3Strength, Latency, GraphTag, PortCount
};

struct FilterLibrary { const char* name; const char* label; };
// SteamOS RNN runs on the native ns_source route, never in a private plugin instance.
constexpr FilterLibrary filters[] = {
    {"frame-mic-denoise.so", "frame_mic_denoise"},
    {"frame-mic-fft-v2.so", "frame_mic_fft_v2"},
    {"frame-mic-xiphrnn.so", "frame_mic_xiphrnn"},
    {"frame-mic-fft-v3.so", "frame_mic_fft_v3"},
};

std::string libraryPath(const char* name) {
    const char* directory = std::getenv("LADSPA_PATH");
    return name[0] == '/' || !directory || !*directory ? name : std::string(directory) + "/" + name;
}

struct Algorithm {
    void* library = nullptr;
    const LADSPA_Descriptor* descriptor = nullptr;
    LADSPA_Handle instance = nullptr;
    std::vector<float> controls;
    std::array<float, kBlock> input {}, output {};
    std::vector<float> history;
    size_t cursor = 0, historyFrames = 0;
    unsigned long strength = kNoPort, vad = kNoPort, grace = kNoPort, latency = kNoPort;
    float actualLatency = 0;
    unsigned silentOutputFrames = 0;
    const unsigned silentOutputLimit;

    explicit Algorithm(unsigned rate) : history(rate / 4 + 2), silentOutputLimit(rate / 2) {}

    ~Algorithm() {
        if (instance) {
            if (descriptor->deactivate) descriptor->deactivate(instance);
            descriptor->cleanup(instance);
        }
        if (library) dlclose(library);
    }

    bool load(const FilterLibrary& filter, unsigned long rate, const char* directory = nullptr) {
        const std::string path = directory && filter.name[0] != '/'
            ? std::string(directory) + "/" + filter.name : libraryPath(filter.name);
        library = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library) return false;
        using Descriptor = const LADSPA_Descriptor* (*)(unsigned long);
        const auto describe = reinterpret_cast<Descriptor>(dlsym(library, "ladspa_descriptor"));
        if (!describe) return false;
        for (unsigned long index = 0; (descriptor = describe(index)); ++index) {
            if (std::string_view(descriptor->Label) == filter.label) break;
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

    bool process(const float* samples, unsigned count, bool passthrough) {
        if (instance) {
            std::transform(samples, samples + count, input.begin(), [](float sample) {
                return std::isfinite(sample) ? sample : 0.0f;
            });
            descriptor->run(instance, count);
        } else if (passthrough) {
            std::transform(samples, samples + count, output.begin(), [](float sample) {
                return std::isfinite(sample) ? sample : 0.0f;
            });
        } else {
            return false;
        }
        bool silent = true;
        for (unsigned i = 0; i < count; ++i) {
            if (!std::isfinite(output[i])) return false;
            silent &= output[i] == 0.0f;
        }
        // A configured voice gate may legitimately emit exact zeros. Digital
        // silence from the microphone is also normal and must never fail a DSP.
        const bool gated = vad != kNoPort && controls[vad] > 0.0f;
        if (!instance || gated || !silent || !count) {
            silentOutputFrames = 0;
            return true;
        }
        const auto [min, max] = std::minmax_element(input.begin(), input.begin() + count);
        // A DC offset may also be removed intentionally. Require audible
        // variation, even at a quiet level, to accumulate failure evidence.
        constexpr float kMinimumSignalRange = 6.0f / 32768.0f;
        if (*max - *min >= kMinimumSignalRange) silentOutputFrames += count;
        return silentOutputFrames < silentOutputLimit;
    }

    void remember(float sample) {
        history[cursor] = sample;
        if (++cursor == history.size()) cursor = 0;
        historyFrames = std::min(historyFrames + 1, history.size());
    }

    float delayed(float padding) const {
        const auto offset = static_cast<size_t>(padding);
        if (offset >= historyFrames) return 0.0f;
        const size_t index = cursor > offset ? cursor - offset - 1 : cursor + history.size() - offset - 1;
        const float fraction = padding - static_cast<float>(offset);
        const float previous = offset + 1 < historyFrames ? history[index ? index - 1 : history.size() - 1] : 0.0f;
        return history[index] + fraction * (previous - history[index]);
    }
};

enum class SlotState { Free, Ready, InUse };
static_assert(std::atomic<SlotState>::is_always_lock_free);

struct PluginSlot {
    std::atomic<SlotState> state {SlotState::Free};
    int mode = 0;
    std::unique_ptr<Algorithm> algorithm;
};

struct Switcher {
    Algorithm off;
    std::array<PluginSlot, 2> slots;
    std::array<PluginSlot*, kExperimental + 1> inUse {};
    std::array<float*, PortCount> ports {};
    std::atomic<uint64_t> status {0};
    std::atomic<uint64_t> processedFrames {0};
    uint64_t observedFrames = 0;
    uint16_t graphTag = 0;
    std::atomic<uint64_t> prepareRequest {0};
    std::atomic<uint64_t> prepareFailure {0};
    std::atomic<unsigned> available {1U << kOff};
    std::array<std::string, std::size(filters)> paths;
    uint64_t checkedRequest = 0;
    unsigned availabilityChecks = 0;
    int current = 0, candidate = 0, failed = 0;
    int standby = 0;
    LiveNoiseRequest selection;
    unsigned rate, fadeLength, fadePosition = 0, candidateFrames = 0, standbyFrames = 0;
    unsigned retryFrames = 0;
    unsigned failedBackups = 0;
    float latency = 0;

    explicit Switcher(unsigned long sampleRate)
        : off(sampleRate), rate(static_cast<unsigned>(sampleRate)), fadeLength(std::max(1U, rate / 100)) {
        for (size_t i = 0; i < paths.size(); ++i) paths[i] = libraryPath(filters[i].name);
        refreshAvailability();
        publish();
        const std::lock_guard lock(instancesMutex);
        instances.push_back(this);
    }

    ~Switcher() {
        const std::lock_guard lock(instancesMutex);
        instances.remove(this);
    }

    void refreshAvailability() {
        unsigned mask = 1U << kOff;
        for (size_t i = 0; i < paths.size(); ++i) {
            const auto& path = paths[i];
            // Bare names are resolved by the runtime loader.
            if (path.find('/') == std::string::npos || access(path.c_str(), R_OK) == 0) mask |= 1U << (i + kLegacy);
        }
        available.store(mask, std::memory_order_release);
    }

    bool has(int mode) const {
        return mode >= kOff && mode <= kExperimental &&
               (available.load(std::memory_order_acquire) & (1U << mode));
    }

    int backupMode() const {
        for (const int mode : {kFftV2, kLegacy, kXiph, kExperimental}) {
            if (has(mode) && !(failedBackups & (1U << mode))) return mode;
        }
        return 0;
    }

    // Only the filter host's control thread allocates, prefaults and destroys
    // plugin instances. A slot is pinned from the audio thread's claim to release.
    void prepare() {
        const auto requested = request.load(std::memory_order_acquire);
        if (requested != checkedRequest || ++availabilityChecks >= 10) {
            checkedRequest = requested;
            availabilityChecks = 0;
            refreshAvailability();
        }
        const auto loading = prepareRequest.load(std::memory_order_acquire);
        const int mode = loading & 7;
        PluginSlot* spare = nullptr;
        bool present = false;
        for (auto& slot : slots) {
            auto state = slot.state.load(std::memory_order_acquire);
            if (state == SlotState::Ready && slot.mode != mode &&
                slot.state.compare_exchange_strong(state, SlotState::Free, std::memory_order_acq_rel)) {
                state = SlotState::Free;
            }
            if (state == SlotState::Free) {
                slot.algorithm.reset();
                spare = &slot;
            } else if (slot.mode == mode) {
                present = true;
            }
        }
        if (mode < kLegacy || mode > kExperimental || present || !spare || prepareFailure.load(std::memory_order_relaxed) == loading) return;
        try {
            auto prepared = std::make_unique<Algorithm>(rate);
            if (prepared->load(filters[mode - kLegacy], rate)) {
                if (prepareRequest.load(std::memory_order_acquire) == loading) {
                    spare->mode = mode;
                    spare->algorithm = std::move(prepared);
                    spare->state.store(SlotState::Ready, std::memory_order_release);
                }
                return;
            }
        } catch (const std::bad_alloc&) {}
        prepareFailure.store(loading, std::memory_order_release);
    }

    Algorithm* algorithm(int mode) {
        if (mode == kOff) return &off;
        return inUse[mode] ? inUse[mode]->algorithm.get() : nullptr;
    }

    uint64_t requestPreparation(int mode) {
        auto loading = prepareRequest.load(std::memory_order_relaxed);
        if ((loading & 7) != static_cast<unsigned>(mode)) {
            loading = ((loading >> 3) + 1) * 8 + static_cast<unsigned>(mode);
            prepareRequest.store(loading, std::memory_order_release);
        }
        return loading;
    }

    bool claim(int mode) {
        for (auto& slot : slots) {
            auto expected = SlotState::Ready;
            if (!slot.state.compare_exchange_strong(expected, SlotState::InUse, std::memory_order_acquire)) continue;
            if (slot.mode == mode) {
                inUse[mode] = &slot;
                return true;
            }
            slot.state.store(SlotState::Ready, std::memory_order_release);
        }
        return false;
    }

    void releaseUnused() {
        for (int mode = kLegacy; mode <= kExperimental; ++mode) {
            if (!inUse[mode] || mode == current || mode == candidate || mode == standby) continue;
            auto* slot = inUse[mode];
            inUse[mode] = nullptr;
            slot->state.store(SlotState::Free, std::memory_order_release);
        }
    }

    void publish() {
        const bool settling = current && current == selection.mode() && latency != algorithm(current)->actualLatency;
        const uint64_t generation = settling ? 0 : selection.generation();
        const uint64_t state = available.load(std::memory_order_acquire) |
            (current << 8) | (failed << 12) | (generation << 16) | (uint64_t{graphTag} << kGraphTagShift);
        if (status.load(std::memory_order_relaxed) != state) status.store(state, std::memory_order_release);
    }

    void reset() {
        graphTag = 0;
        current = candidate = failed = standby = 0;
        selection = {};
        fadePosition = candidateFrames = standbyFrames = retryFrames = failedBackups = 0;
        off.cursor = off.historyFrames = 0;
        requestPreparation(0);
        releaseUnused();
        latency = 0.0f;
        if (ports[Latency]) *ports[Latency] = latency;
        publish();
    }

    unsigned warmupFrames(int mode) const {
        return mode == kOff ? 0 : mode == kFftV2 ? rate * 65 / 100 :
            mode == kExperimental ? rate * 5 / 4 : rate / 4;
    }

    void startCandidate(int mode) {
        candidate = mode;
        fadePosition = 0;
        if (mode == standby) {
            candidateFrames = standbyFrames;
            standby = 0;
        } else {
            candidateFrames = 0;
            if (auto* prepared = algorithm(mode); prepared && mode != kOff) prepared->historyFrames = 0;
        }
    }

    void startFallback() {
        // Preserve capture after a real DSP failure while a backup is prepared.
        if (!current) current = kOff;
        if (const int backup = backupMode()) {
            startCandidate(backup);
        } else {
            retryFrames = rate * 2;
        }
    }

    void retryAfterFailure(int mode, unsigned delay) {
        failed = selection.mode();
        failedBackups |= 1U << mode;
        retryFrames = delay;
        if (failed != kOff && current <= kOff) startFallback();
    }

    void select(LiveNoiseRequest next) {
        if (next.value == selection.value) return;
        const int mode = next.mode();
        if (fadePosition && mode && current != kOff && candidate != kOff) return;
        selection = next;
        candidate = failed = fadePosition = retryFrames = failedBackups = 0;
        if (!mode) {
            current = standby = 0;
            return;
        }
        if (mode == kOff && !current && !standby) {
            standby = backupMode();
            standbyFrames = 0;
        }
        if (!has(mode)) {
            failed = mode;
            retryFrames = rate * 2;
            if (current <= kOff) {
                if (!current) current = kOff;
                if (standby) startCandidate(standby);
                else startFallback();
            }
        } else if (mode != current) {
            startCandidate(mode);
        }
        if (mode != kOff) standby = 0;
    }

    void claimPrepared() {
        const int wanted = candidate > kOff && !algorithm(candidate) ? candidate :
            standby && !algorithm(standby) ? standby : 0;
        const auto loading = requestPreparation(wanted);
        if (!wanted || claim(wanted) || prepareFailure.load(std::memory_order_acquire) != loading) return;
        requestPreparation(0);
        if (wanted == candidate) {
            candidate = 0;
            retryAfterFailure(wanted, rate * 2);
        } else {
            failedBackups |= 1U << wanted;
            standby = backupMode();
            standbyFrames = 0;
        }
    }

    bool process(int mode, Algorithm& algo, const float* input, unsigned count) {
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
        if (!frames || !ports[Input] || !ports[Output]) return;
        const float tag = ports[GraphTag] ? *ports[GraphTag] : 0.0f;
        const auto nextTag = tag >= 1 && tag <= UINT16_MAX ? static_cast<uint16_t>(tag) : uint16_t{0};
        if (nextTag != graphTag) {
            status.fetch_and(kStateMask, std::memory_order_acq_rel);
            graphTag = nextTag;
        }
        for (unsigned long offset = 0; offset < frames;) {
            const auto count = static_cast<unsigned>(std::min<unsigned long>(kBlock, frames - offset));
            select({request.load(std::memory_order_acquire)});
            if (retryFrames && !candidate) {
                retryFrames -= std::min(retryFrames, count);
                if (!retryFrames) {
                    failedBackups = 0;
                    if (has(selection.mode())) startCandidate(selection.mode());
                    else if (current <= kOff) startFallback();
                    else retryFrames = rate * 2;
                }
            }
            releaseUnused();
            claimPrepared();
            const auto* input = ports[Input] + offset;
            if (auto* warm = algorithm(standby)) {
                if (process(standby, *warm, input, count)) {
                    for (unsigned i = 0; i < count; ++i) warm->remember(warm->output[i]);
                    standbyFrames = std::min(standbyFrames + count, warmupFrames(standby) + rate / 4);
                } else {
                    standbyFrames = 0;
                    warm->historyFrames = 0;
                }
            }

            auto* outgoing = algorithm(current);
            auto* incoming = algorithm(candidate);
            if (outgoing && !process(current, *outgoing, input, count)) {
                const int previous = current;
                failedBackups |= 1U << previous;
                current = kOff;
                outgoing = &off;
                process(kOff, off, input, count);
                if (!candidate) retryAfterFailure(previous, rate / 4);
            }
            if (incoming && !process(candidate, *incoming, input, count)) {
                const int rejected = candidate;
                candidate = fadePosition = 0;
                incoming = nullptr;
                retryAfterFailure(rejected, rate * 2);
            }
            if (!outgoing && current == kOff) {
                outgoing = &off;
                process(kOff, off, input, count);
            }
            render(outgoing, incoming, input, ports[Output] + offset, count);
            releaseUnused();
            offset += count;
        }
        if (ports[Latency]) *ports[Latency] = latency;
        processedFrames.fetch_add(frames, std::memory_order_release);
        publish();
    }

    void render(Algorithm* outgoing, Algorithm* incoming, const float* input, float* output, unsigned count) {
        constexpr float slew = 1.0f / 32.0f;  // Transition at most one sample per 32 frames.
        const float native = outgoing ? outgoing->actualLatency : 0.0f;
        const float aligned = incoming ? std::max(native, incoming->actualLatency) : native;
        if (!incoming && latency == native && outgoing) {
            for (unsigned i = 0; i < count; ++i) {
                outgoing->remember(outgoing->output[i]);
                if (outgoing != &off) off.remember(std::isfinite(input[i]) ? input[i] : 0.0f);
            }
            std::copy_n(outgoing->output.data(), count, output);
            return;
        }
        const unsigned warmFrames = warmupFrames(candidate);
        const auto readyAt = warmFrames + static_cast<unsigned>(std::ceil(aligned));
        const auto alignmentFrames = static_cast<unsigned>(std::ceil((aligned - native) / slew));
        const auto alignAt = warmFrames - std::min(warmFrames, alignmentFrames);
        if (!outgoing) latency = aligned;
        for (unsigned i = 0; i < count; ++i) {
            // Align only during a handoff. Moving the read position gradually
            // keeps the old stream continuous when the algorithms differ in latency.
            const float target = outgoing && candidateFrames < alignAt ? native : aligned;
            latency += std::clamp(target - latency, -slew, slew);
            if (outgoing) outgoing->remember(outgoing->output[i]);
            if (outgoing != &off && incoming != &off) off.remember(std::isfinite(input[i]) ? input[i] : 0.0f);
            output[i] = outgoing ? outgoing->delayed(latency - native) : 0.0f;
            if (!incoming) continue;
            incoming->remember(incoming->output[i]);
            if (candidateFrames <= warmFrames + rate / 4) ++candidateFrames;
            if (candidateFrames <= readyAt || latency != aligned || incoming->silentOutputFrames) continue;
            if (outgoing) {
                const float amount = static_cast<float>(std::min(++fadePosition, fadeLength)) / fadeLength;
                const float next = incoming->delayed(target - incoming->actualLatency);
                output[i] += (next - output[i]) * amount;
            } else {
                output[i] = incoming->delayed(target - incoming->actualLatency);
                fadePosition = fadeLength;
            }
        }
        if (incoming && fadePosition >= fadeLength) {
            if (candidate == kOff && current > kOff) {
                standby = current;
                standbyFrames = warmupFrames(standby) + rate / 4;
            }
            current = candidate;
            candidate = fadePosition = 0;
            if (current == selection.mode()) {
                failed = 0;
                retryFrames = failedBackups = 0;
            }
        }
    }
};

constexpr int audioIn = kPortAudio | kPortInput, audioOut = kPortAudio | kPortOutput;
constexpr int controlIn = kPortControl | kPortInput, controlOut = kPortControl | kPortOutput;
const LADSPA_PortDescriptor kPorts[] = {
    audioIn, audioOut, controlIn, controlIn, controlIn, controlIn, controlIn, controlOut, controlIn
};
const char* const kNames[] = {"Input", "Output", "VAD Threshold (%)", "VAD Grace Period (ms)",
                             "Legacy Strength (dB)", "FFT-v2 Strength (dB)", "FFT-Experimental Strength (dB)",
                             "latency", kLiveNoiseGraphPort};
const LADSPA_PortRangeHint kHints[] = {{}, {}, {kHintBounded, 0, 100}, {kHintBounded, 0, 2000},
    {kHintBounded | kHintDefaultMiddle, 0, 40}, {kHintBounded | kHintDefaultMiddle, 0, 40},
    {kHintBounded | kHintDefaultMiddle, 0, 40}, {}, {kHintBounded, 0, UINT16_MAX}};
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

uint64_t observeNoise(uint64_t selection, std::optional<uint16_t> graph, uint64_t* frames) {
    request.store(selection, std::memory_order_release);
    const std::lock_guard lock(instancesMutex);
    uint64_t available = 0;
    uint64_t state = 0;
    uint64_t progress = 0;
    unsigned matching = 0;
    for (auto* instance : instances) {
        instance->prepare();
        const auto before = instance->status.load(std::memory_order_acquire);
        const auto currentFrames = instance->processedFrames.load(std::memory_order_acquire);
        const auto snapshot = instance->status.load(std::memory_order_acquire);
        const auto advanced = currentFrames - instance->observedFrames;
        instance->observedFrames = currentFrames;
        available |= instance->available.load(std::memory_order_relaxed);
        if (graph && (*graph == 0 || *graph != before >> kGraphTagShift ||
                      *graph != snapshot >> kGraphTagShift)) continue;
        ++matching;
        state = snapshot & kStateMask;
        progress = advanced;
    }
    // Two instances can overlap while a graph is replaced. Only the DSP
    // processing the selected PipeWire capture may advance its watchdog.
    if (matching == 1) heartbeat += progress;
    if (frames) *frames = heartbeat;
    return matching == 1 ? state : available;
}

}  // namespace

extern "C" __attribute__((visibility("default"))) const LADSPA_Descriptor* ladspa_descriptor(unsigned long index) {
    return index == 0 ? &kDescriptor : nullptr;
}

extern "C" __attribute__((visibility("default"))) const RecordedNoiseProcessor* frame_mic_recorded_noise_processor_v1() {
    static const RecordedNoiseProcessor processor = {
        [](const char* directory, int mode, unsigned rate, float vad, float grace, float strength, unsigned* latency) -> void* {
            if (mode < kOff || mode == kValve || mode > kExperimental || rate < 8000 || rate > 384000 || !latency) return nullptr;
            try {
                auto algorithm = std::make_unique<Algorithm>(rate);
                if (mode != kOff && !algorithm->load(filters[mode - kLegacy], rate, directory)) return nullptr;
                if (algorithm->vad != kNoPort) algorithm->controls[algorithm->vad] = std::clamp(vad, 0.0f, 100.0f);
                if (algorithm->grace != kNoPort) algorithm->controls[algorithm->grace] = std::clamp(grace, 0.0f, 2000.0f);
                if (algorithm->strength != kNoPort) algorithm->controls[algorithm->strength] = std::clamp(strength, 0.0f, 40.0f);
                *latency = static_cast<unsigned>(std::lround(algorithm->actualLatency));
                return algorithm.release();
            } catch (const std::bad_alloc&) {
                return nullptr;
            }
        },
        [](void* handle, const int16_t* pcm, int16_t* output, size_t frames) {
            auto& algorithm = *static_cast<Algorithm*>(handle);
            std::array<float, kBlock> input;
            for (size_t offset = 0; offset < frames;) {
                const auto count = static_cast<unsigned>(std::min<size_t>(kBlock, frames - offset));
                for (unsigned i = 0; i < count; ++i) input[i] = pcm ? pcm[offset + i] / 32768.0f : 0.0f;
                if (!algorithm.process(input.data(), count, true)) return false;
                for (unsigned i = 0; i < count && output; ++i) {
                    const float sample = std::clamp(algorithm.output[i], -1.0f, 32767.0f / 32768.0f);
                    output[offset + i] = static_cast<int16_t>(std::lround(sample * 32768.0f));
                }
                offset += count;
            }
            return true;
        },
        [](void* handle) { delete static_cast<Algorithm*>(handle); },
    };
    return &processor;
}

extern "C" __attribute__((visibility("default"))) uint64_t frame_mic_live_noise_v2(uint64_t selection, uint64_t* frames) {
    return observeNoise(selection, std::nullopt, frames);
}

extern "C" __attribute__((visibility("default"))) uint64_t frame_mic_live_noise_v3(
    uint64_t selection, uint16_t graph, uint64_t* frames) {
    return observeNoise(selection, graph, frames);
}
