#pragma once

#include <charconv>
#include <string_view>

inline constexpr char kLiveNoiseSource[] = "frame_mic_live_noise_source";
inline constexpr char kLiveNoiseCapture[] = "frame_mic_live_noise_capture";
inline constexpr char kLiveNoisePlugin[] = "frame-mic-live-noise.so";
inline constexpr char kLiveNoiseRequest[] = "frame-mic.live-noise-request";
inline constexpr char kLiveNoiseState[] = "frame-mic.live-noise-state";

struct LiveNoiseState {
    unsigned value = 0;

    bool available(int mode) const { return mode >= 1 && mode <= 6 && (value & (1U << mode)); }
    int active() const { return (value >> 8) & 7; }
    int failed() const { return (value >> 12) & 7; }

    static LiveNoiseState parse(std::string_view text) {
        LiveNoiseState state;
        if (text.empty()) return state;
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, state.value);
        return result.ec == std::errc{} && result.ptr == end ? state : LiveNoiseState{};
    }
};
