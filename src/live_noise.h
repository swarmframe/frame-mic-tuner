#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>

inline constexpr char kLiveNoiseSource[] = "frame_mic_live_noise_source";
inline constexpr char kLiveNoiseCapture[] = "frame_mic_live_noise_capture";
inline constexpr char kLiveNoisePlugin[] = "frame-mic-live-noise.so";
inline constexpr char kLiveNoiseRequest[] = "frame-mic.live-noise-request";
inline constexpr char kLiveNoiseState[] = "frame-mic.live-noise-state";
inline constexpr char kLiveNoiseControl[] = "frame_mic_live_noise_v2";
inline constexpr char kLiveNoiseGraphControl[] = "frame_mic_live_noise_v3";
inline constexpr char kLiveNoiseGraphPort[] = "Graph tag";
inline constexpr uint64_t kLiveNoiseStalled = uint64_t{1} << 7;
using LiveNoiseControl = uint64_t (*)(uint64_t request, uint64_t* frames);
using LiveNoiseGraphControl = uint64_t (*)(uint64_t request, uint16_t graph, uint64_t* frames);
inline constexpr char kRecordedNoiseProcessor[] = "frame_mic_recorded_noise_processor_v1";
struct RecordedNoiseProcessor {
    void* (*create)(const char* libraryDirectory, int mode, unsigned rate, float vad, float grace,
                    float strength, unsigned* latency);
    bool (*process)(void* processor, const int16_t* input, int16_t* output, std::size_t frames);
    void (*destroy)(void* processor);
};
using GetRecordedNoiseProcessor = const RecordedNoiseProcessor* (*)();

struct LiveNoiseRequest {
    uint64_t value = 0;

    static LiveNoiseRequest make(int mode, uint32_t generation) {
        return {(static_cast<uint64_t>(generation) << 3) | static_cast<unsigned>(mode)};
    }
    int mode() const { return value & 7; }
    uint32_t generation() const { return value >> 3; }

    static LiveNoiseRequest parse(std::string_view text) {
        if (text.empty()) return {};
        LiveNoiseRequest request;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, request.value);
        return result.ec == std::errc{} && result.ptr == end && request.value >> 35 == 0 &&
               request.generation() && request.mode() >= 1 && request.mode() <= 6 ? request : LiveNoiseRequest{};
    }
};

struct LiveNoiseState {
    uint64_t value = 0;

    bool available(int mode) const { return mode >= 1 && mode <= 6 && (value & (1U << mode)); }
    int active() const { return (value >> 8) & 7; }
    int failed() const { return (value >> 12) & 7; }
    uint32_t generation() const { return value >> 16; }
    bool applied(LiveNoiseRequest request) const {
        return request.generation() && generation() == request.generation() &&
               active() == request.mode() && failed() != request.mode();
    }

    static LiveNoiseState parse(std::string_view text) {
        LiveNoiseState state;
        if (text.empty()) return state;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, state.value);
        return result.ec == std::errc{} && result.ptr == end && state.value >> 48 == 0 &&
               state.active() <= 6 && state.failed() <= 6 ? state : LiveNoiseState{};
    }
};
