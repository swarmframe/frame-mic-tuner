// SPDX-License-Identifier: MIT
#include "denoise/ladspa.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr double kPi = 3.14159265358979323846;
using Audio = std::vector<float>;

void require(bool pass, const char* message) {
    if (!pass) throw std::runtime_error(message);
}

struct Result {
    Audio audio;
    int delay;
    float activatedDelay;
};

Result process(const char* plugin, const Audio& input, int chunk, float strength = 20.0f,
               int rate = kRate, bool inPlace = false, const Audio* beforeActivation = nullptr) {
    void* library = dlopen(plugin, RTLD_NOW | RTLD_LOCAL);
    require(library != nullptr, dlerror());
    const auto descriptor = reinterpret_cast<const LADSPA_Descriptor* (*)(unsigned long)>(dlsym(library, "ladspa_descriptor"));
    require(descriptor != nullptr, "missing LADSPA descriptor");
    const auto& filter = *descriptor(0);
    require(filter.PortCount == 3 || filter.PortCount == 4, "unexpected ports");
    auto instance = filter.instantiate(&filter, rate);
    require(instance != nullptr, "filter initialization failed");
    float delay = -1;
    if (filter.PortCount == 4) filter.connect_port(instance, 2, &strength);
    filter.connect_port(instance, filter.PortCount - 1, &delay);
    filter.activate(instance);
    if (beforeActivation != nullptr) {
        Audio previous = *beforeActivation;
        filter.connect_port(instance, 0, previous.data());
        filter.connect_port(instance, 1, previous.data());
        filter.run(instance, previous.size());
        filter.activate(instance);
    }
    const float activatedDelay = delay;

    Audio source = input;
    Audio output(inPlace ? 0 : input.size());
    for (size_t pos = 0; pos < source.size(); pos += chunk) {
        filter.connect_port(instance, 0, source.data() + pos);
        filter.connect_port(instance, 1, (inPlace ? source.data() : output.data()) + pos);
        filter.run(instance, std::min(static_cast<size_t>(chunk), source.size() - pos));
    }
    filter.cleanup(instance);
    dlclose(library);
    require(std::isfinite(delay) && delay >= 0, "invalid latency report");
    return {inPlace ? std::move(source) : std::move(output), static_cast<int>(delay), activatedDelay};
}

double level(const Audio& input, const Result& output, double start, double end, bool projection = false) {
    double signal = 0;
    double reference = 0;
    for (int i = static_cast<int>(kRate * start); i < static_cast<int>(kRate * end); ++i) {
        const double x = input[i];
        const double y = output.audio[i + output.delay];
        signal += projection ? x * y : y * y;
        reference += x * x;
    }
    return (projection ? 20 : 10) * std::log10(std::abs(signal) / reference);
}

Audio whiteNoise(std::size_t samples, float rms, unsigned seed) {
    Audio noise(samples);
    std::mt19937 rng(seed);
    std::normal_distribution<float> normal(0.0f, rms);
    for (float& sample : noise) sample = normal(rng);
    return noise;
}

void shapeNoise(Audio& audio, double cutoff, bool highPass = false) {
    const double angle = 2 * kPi * cutoff / kRate;
    const double cosine = std::cos(angle);
    const double alpha = std::sin(angle) / std::sqrt(2.0);
    const double b0 = (highPass ? 1 + cosine : 1 - cosine) / (2 * (1 + alpha));
    const double b1 = highPass ? -2 * b0 : 2 * b0;
    const double a1 = -2 * cosine / (1 + alpha);
    const double a2 = (1 - alpha) / (1 + alpha);
    double z1 = 0;
    double z2 = 0;
    for (float& sample : audio) {
        const double y = b0 * sample + z1;
        z1 = b1 * sample - a1 * y + z2;
        z2 = b0 * sample - a2 * y;
        sample = static_cast<float>(y);
    }
}

void setRms(Audio& audio, float rms) {
    double total = 0;
    for (double sample : audio) total += sample * sample;
    const double scale = rms / std::sqrt(total / audio.size());
    for (float& sample : audio) sample *= scale;
}

void checkStreaming(const char* plugin, int rate, int expectedDelay, int tolerance = 0, bool latencyOnActivation = false) {
    Audio input(rate / 4);
    const int peak = rate / 10;
    input[peak] = 0.5f;
    input[peak + 37] = std::numeric_limits<float>::quiet_NaN();
    const auto a = process(plugin, input, 256, 20, rate);
    const auto b = process(plugin, input, 777, 20, rate, true);
    require(a.audio == b.audio, "chunk size or in-place processing changed the result");
    require(std::all_of(a.audio.begin(), a.audio.end(), [](float x) { return std::isfinite(x); }), "non-finite output");
    const auto max = std::max_element(a.audio.begin(), a.audio.end(),
                                      [](float x, float y) { return std::abs(x) < std::abs(y); });
    if (latencyOnActivation) require(a.activatedDelay == expectedDelay, "incorrect latency before the first run");
    require(std::abs(a.delay - expectedDelay) <= tolerance &&
            std::abs(max - a.audio.begin() - peak - a.delay) <= tolerance, "incorrect impulse latency");
}

void checkXiphActivation(const char* plugin) {
    Audio signal = whiteNoise(kRate / 4, 0.02f, 91);
    std::fill_n(signal.begin(), kRate / 20, 0.0f);
    const Audio previous = whiteNoise(kRate / 8 + 17, 0.07f, 29);
    const auto fresh = process(plugin, signal, 137);
    const auto restarted = process(plugin, signal, 137, 20, kRate, false, &previous);
    require(fresh.audio == restarted.audio, "XiphRNN kept previous samples or inference state after activation");
    require(std::all_of(fresh.audio.begin(), fresh.audio.begin() + kRate / 20, [](float x) { return x == 0.0f; }),
            "XiphRNN warmup leaked into the recording");
}

void checkFftV2ColdSilence(const char* plugin) {
    constexpr int quietSeconds = 5;
    constexpr double first = quietSeconds;
    Audio noise = whiteNoise((quietSeconds + 1) * kRate, 0.01f, 1337);
    std::fill_n(noise.begin(), quietSeconds * kRate, 0.0f);
    const auto output = process(plugin, noise, 480);
    const double attenuation = level(noise, output, first, first + 0.2);

    Audio foreground(noise.size());
    auto mixed = noise;
    for (size_t i = quietSeconds * kRate; i < foreground.size(); ++i) {
        const double phase = 2 * kPi * 190 * i / kRate;
        foreground[i] = 0.009f * (std::sin(phase) + 0.36 * std::sin(2 * phase) + 0.21 * std::sin(4 * phase));
        mixed[i] += foreground[i];
    }
    const auto withForeground = process(plugin, mixed, 480);
    const double foregroundChange = level(foreground, withForeground, first, first + 0.2, true);
    std::printf("cold_silence_first_200ms_noise_db=%.3f foreground_db=%.3f\n", attenuation, foregroundChange);
    require(attenuation < -1.2, "FFT-v2 passed cold broadband noise after digital silence");
    require(foregroundChange > -0.7, "FFT-v2 attenuated the cold foreground onset");
}

void checkFft(const char* legacy, const char* v2) {
    Audio input(12 * kRate);
    Audio tone(input.size());
    Audio ambience(input.size());
    Audio stepped(input.size());
    Audio breath(input.size());
    Audio breathMix(input.size());
    std::mt19937 rng(225);
    std::normal_distribution<float> normal;
    double phase = 0;
    for (size_t i = 0; i < input.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        phase += 2 * kPi * (181 + 7 * std::sin(2 * kPi * 3.1 * time)) / kRate;
        for (int h = 1; h <= 4; ++h) tone[i] += static_cast<float>(0.015 / h * std::sin(h * phase));
        ambience[i] = 0.002f * normal(rng);
        stepped[i] = time < 3.0 ? ambience[i] : ambience[i] * std::sqrt(10.0f);
        input[i] = tone[i] + ambience[i];
        if (time > 2.5 && time < 2.8) {
            const double envelope = std::sin(kPi * (time - 2.5) / 0.3);
            breath[i] = static_cast<float>(0.002 * normal(rng) * envelope * envelope);
        }
        breathMix[i] = ambience[i] + breath[i];
    }
    const auto tones = process(v2, input, 513);
    require(level(tone, tones, 0, 0.5, true) > -5, "filter suppressed a cold-start foreground tone");
    require(level(tone, tones, 9.5, 10.5, true) > -6, "filter learned a sustained foreground tone");

    const auto fan = process(v2, stepped, 513);
    const auto previousFan = process(legacy, stepped, 513);
    require(level(stepped, fan, 3.7, 4) > -6, "filter accepted a broadband edge without corroboration");
    require(level(stepped, fan, 4.7, 5.4) < -14 &&
                level(stepped, fan, 4.7, 5.4) < level(stepped, previousFan, 4.7, 5.4) - 8,
            "filter did not settle after a sustained, ambiguous broadband step");
    require(level(stepped, fan, 9.5, 10.5) < -18, "filter lost steady-state suppression");
    const auto breathNew = process(v2, breathMix, 513);
    const auto breathOld = process(legacy, breathMix, 513);
    require(level(breath, breathNew, 2.5, 2.8, true) > level(breath, breathOld, 2.5, 2.8, true) + 2,
            "filter lost a low-level broadband attack");

    Audio low(2 * kRate);
    for (size_t i = 0; i < low.size(); ++i) low[i] = static_cast<float>(0.3 * std::sin(2 * kPi * i * 60 / kRate));
    const auto bypass = process(v2, low, 137, 0);
    const auto nearZero = process(v2, low, 137, 0.01f);
    require(level(low, nearZero, 0.5, 1.5) > -0.02, "filter strength control cut low frequencies near zero");
    for (size_t i = 0; i + bypass.delay < low.size(); ++i) {
        require(std::abs(bypass.audio[i + bypass.delay] - low[i]) < 1e-6, "filter zero strength did not reconstruct input");
    }
}

void checkFftV2MuteProfile(const char* v2, bool report) {
    auto input = whiteNoise(11 * kRate, 0.002f, 350);
    std::fill(input.begin() + 5 * kRate, input.begin() + 9 * kRate, 0.0f);
    const auto afterMute = process(v2, input, 137);
    const double resumed = level(input, afterMute, 9.03, 9.25);
    const double steady = level(input, afterMute, 4.5, 4.9);
    if (report) std::printf("digital_mute,350,%f,%f,%f\n", resumed, resumed, steady);
    else require(resumed < -15, "a long digital mute erased learned noise suppression");

    auto repeated = whiteNoise(16 * kRate, 0.002f, 350);
    std::fill(repeated.begin() + 5 * kRate, repeated.begin() + 9 * kRate, 0.0f);
    std::fill(repeated.begin() + 9 * kRate + 12480, repeated.begin() + 13 * kRate, 0.0f);
    const auto afterShortResume = process(v2, repeated, 137);
    const double secondResume = level(repeated, afterShortResume, 13.03, 13.20);
    if (report) std::printf("repeated_digital_mute,350,%f,%f,%f\n", secondResume, secondResume, steady);
    else require(secondResume < -15, "a short active interval between long mutes lost the last trained profile");
}

void checkFftResume(const char* v2) {
    const auto noise = whiteNoise(6 * kRate, 0.002f, 225);
    // Resume at opposite ends of the first active hop and in between.
    for (int firstHopSamples : {8, 128, 512}) {
        Audio input = noise;
        const int resume = 320 * 512 - firstHopSamples;
        std::fill(input.begin() + 3 * kRate, input.begin() + resume, 0.0f);
        const auto output = process(v2, input, 137);
        const double start = static_cast<double>(resume) / kRate;
        require(level(input, output, start + 0.5, start + 0.7) < -15,
                "filter seeded its noise estimate from a partially silent frame");
    }
}

void checkColdModulation(const char* plugin) {
    // Same spectral shape in both cases. Only the first signal has an
    // evolving envelope across bands before settling to a steady floor.
    auto steady = whiteNoise(5 * kRate, 1.0f, 831);
    shapeNoise(steady, 180, true);
    shapeNoise(steady, 2400);
    setRms(steady, 0.002f);
    auto varying = steady;
    for (int i = 0; i < 2 * kRate; ++i) {
        const double phase = static_cast<double>(i % (kRate / 2)) / (kRate / 2);
        varying[i] *= 0.55 + 1.8 * std::abs(phase - 0.5);
    }
    const auto result = process(plugin, varying, 137);
    require(level(varying, result, 0.75, 1.95, true) >= -2.5,
            "cold estimator absorbed sustained modulation into the floor");
    require(level(steady, process(plugin, steady, 513), 1.2, 1.95) <= -18,
            "cold estimator opened on stationary colored noise");
    require(level(steady, result, 3.8, 4.7) <= -18,
            "cold modulation protection did not release on a stable bed");
}

void checkMotorAirflow(const char* plugin) {
    // A burst of low-frequency airflow begins with the foreground.
    // The motor stays at the same speed. A low voice is a separate
    // counterexample to classifying every rise below 135 Hz as wind.
    constexpr int start = 3 * kRate;
    constexpr int end = 5 * kRate;
    for (unsigned seed : {244u, 373u, 695u}) {
        auto noise = whiteNoise(6 * kRate, 0.0006f, seed);
        auto breath = whiteNoise(noise.size(), 1.0f, seed + 1);
        shapeNoise(breath, 400, true);
        shapeNoise(breath, 2100);
        auto wind = whiteNoise(noise.size(), 1.0f, seed + 2);
        shapeNoise(wind, 32, true);
        shapeNoise(wind, 83);
        shapeNoise(wind, 83);
        setRms(wind, 0.0017f);
        Audio voice(noise.size());
        double phase = 0.0;
        for (int i = 0; i < static_cast<int>(noise.size()); ++i) {
            const double time = static_cast<double>(i) / kRate;
            const double motor = 2 * kPi * 188 * time;
            noise[i] += 0.004f * std::sin(motor) + 0.002f * std::sin(2 * motor);
            phase += 2 * kPi * (109 + 6 * std::sin(2 * kPi * 2.7 * time)) / kRate;
            if (i >= start && i < end) {
                const double envelope = 0.7 + 0.3 * std::cos(2 * kPi * 3 * time);
                for (int h = 1; h <= 6; ++h) voice[i] += envelope * std::sin(phase * h) / h;
                noise[i] += wind[i];
            } else breath[i] = 0;
        }
        for (auto* foreground : {&breath, &voice}) {
            double signalPower = 0;
            double noisePower = 0;
            for (int i = start; i < end; ++i) {
                signalPower += (*foreground)[i] * (*foreground)[i];
                noisePower += noise[i] * noise[i];
            }
            const float scale = std::sqrt(noisePower / signalPower) * std::pow(10.0, -6.0 / 20.0);
            auto mix = noise;
            for (int i = start; i < end; ++i) {
                (*foreground)[i] *= scale;
                mix[i] += (*foreground)[i];
            }
            const auto result = process(plugin, mix, 137);
            const double gain = level(*foreground, result, 3, 5, true);
            // A small projection onto the original noise can still
            // conceal a large residual or a polarity error.
            double errorPower = 0.0;
            for (int i = start; i < end; ++i) {
                const double error = result.audio[i + result.delay] - (*foreground)[i];
                errorPower += error * error;
            }
            require(errorPower < signalPower * scale * scale, "motor residual overwhelmed foreground");
            require(level(noise, result, 5.65, 5.97) <= -18, "motor noise returned after foreground");
            if (foreground == &breath) {
                require(std::abs(gain) <= 2.5, "motor airflow removed breath");
                require(level(noise, result, 3, 5, true) <= -18, "airflow leaked under breath");
            } else {
                require(std::abs(gain) <= 2.5, "motor airflow distorted a low fundamental");
                require(level(noise, result, 3, 5, true) <= -18, "airflow leaked under a low voice");
            }
        }
    }
}

void checkFanReentry(const char* plugin, int observedSamples) {
    // Match the same fan after a discontinuity in rotor phase. The weak
    // foreground starts with the fan, without a noise-only adaptation gap.
    constexpr int start = 8 * kRate;
    constexpr int length = 3 * kRate / 2;
    for (unsigned seed : {531u, 843u, 1140u}) {
        auto fan = whiteNoise(11 * kRate, 0.0007f, seed);
        auto air = whiteNoise(fan.size(), 1.0f, seed + 1);
        shapeNoise(air, 290, true);
        shapeNoise(air, 1600);
        std::fill_n(air.begin(), start, 0.0f);
        std::fill(air.begin() + start + length, air.end(), 0.0f);
        double airPower = 0;
        double fanPower = 0;
        for (int i = 0; i < static_cast<int>(fan.size()); ++i) {
            const double phase = 2 * kPi * 154 * i / kRate + (i >= start ? 2.4 : 0);
            fan[i] += 0.004f * std::sin(phase) + 0.001f * std::sin(2 * phase);
            if (i >= observedSamples && i < start) fan[i] = 0;
            if (i >= start && i < start + length) {
                airPower += air[i] * air[i];
                fanPower += fan[i] * fan[i];
            }
        }
        auto mix = fan;
        const float scale = std::sqrt(fanPower / airPower) * std::pow(10.0, -6.0 / 20.0);
        for (int i = start; i < start + length; ++i) {
            air[i] *= scale;
            mix[i] += air[i];
        }
        const auto result = process(plugin, mix, 137);
        require(std::abs(level(air, result, 8.0, 9.5, true)) <= 2.5,
                "filter absorbed breath on simultaneous fan and breath reentry");
        require(level(fan, result, 8.0, 9.5, true) <= -18,
                "filter leaked a known motor under the first breath");
        require(level(air, result, 8.0, 8.05, true) >= -2.5,
                "filter lost the first 50 ms of breath after a long mute");
        require(level(fan, result, 9.9, 10.8) <= -18,
                "filter opened the noise floor after breath reentry");
    }
}

void checkProfileSwitch(const char* plugin) {
    // Two devices at similar overall level. Verify that the second
    // spectrum does not inherit the first device's mask, then return.
    auto a = whiteNoise(18 * kRate, 1.0f, 993);
    shapeNoise(a, 1200);
    setRms(a, 0.002f);
    const auto b = whiteNoise(a.size(), 0.002f, 1320);
    auto mix = a;
    std::fill(mix.begin() + 4 * kRate, mix.begin() + 16 * kRate, 0.0f);
    std::copy(b.begin() + 8 * kRate, b.begin() + 12 * kRate, mix.begin() + 8 * kRate);
    const auto result = process(plugin, mix, 137);
    require(level(b, result, 8.12, 8.30) > -1,
            "old profile suppressed a new spectrum at the same input level");
    require(level(b, result, 11.0, 11.8) <= -18,
            "filter did not learn the second device");
    require(level(a, result, 16.12, 16.30) <= -18,
            "filter failed to recall an earlier device after a second mute");
}

void checkBriefProfile(const char* plugin) {
    // Only 1.5 s precede the mute, too little to commit a full profile.
    // Check both outcomes of verifying that short observation.
    for (unsigned seed : {651u, 1031u, 2999u}) {
        auto input = whiteNoise(7 * kRate, 0.002f, seed);
        std::fill(input.begin() + 3 * kRate / 2, input.begin() + 6 * kRate, 0.0f);
        const auto result = process(plugin, input, 137);
        require(level(input, result, 6.12, 6.30) <= -18,
                "missed stable background after a short observation");
        auto changed = input;
        shapeNoise(changed, 850);
        setRms(changed, 0.002f);
        std::copy(changed.begin() + 6 * kRate, changed.end(), input.begin() + 6 * kRate);
        require(level(input, process(plugin, input, 137), 6.12, 6.30) > -1,
                "short observation suppressed a different source");
    }
}

void checkNoiseMemory(const char* plugin) {
    // Four seconds of digital mute exceed the short estimator's reset time.
    // Compare identical post-mute data with and without a learned profile.
    auto warm = whiteNoise(11 * kRate, 0.002f, 350);
    std::fill(warm.begin() + 5 * kRate, warm.begin() + 9 * kRate, 0.0f);
    auto cold = warm;
    std::fill_n(cold.begin(), 5 * kRate, 0.0f);
    const auto remembered = process(plugin, warm, 137);
    const auto fresh = process(plugin, cold, 513);
    require(level(warm, remembered, 9.12, 9.30) < level(cold, fresh, 9.12, 9.30) - 4,
            "noise memory did not accelerate recovery after a long mute");
    require(process(plugin, cold, 137, 20, kRate, true, &warm).audio == fresh.audio,
            "host activation retained a previous session's profile");
    require(process(plugin, warm, 513, 20, kRate, true).audio == remembered.audio,
            "profile matching changed with host buffer size or in-place processing");

    // A different, much quieter source must get a fresh start.
    for (int i = 9 * kRate; i < 11 * kRate; ++i) warm[i] *= 0.1f;
    require(level(warm, process(plugin, warm, 317), 9.06, 9.20) > -1,
            "stale profile suppressed a new source");
}

void checkFftSustainedBreath(const char* v2) {
    constexpr int start = 3 * kRate;
    constexpr double duration = 1.2;
    for (unsigned seed : {25u, 119u, 227u}) {
        auto mix = whiteNoise(6 * kRate, 0.002f, seed);
        const auto source = whiteNoise(mix.size(), 0.002f * std::sqrt(2.0f), 39 * seed + 7);
        Audio breath(mix.size());
        // Give the breath the same spectrum as the established noise bed.
        for (int i = start; i < start + duration * kRate; ++i) {
            const double time = static_cast<double>(i - start) / kRate;
            const double envelope = std::min({1.0, time / 0.015, (duration - time) / 0.030});
            breath[i] = source[i] * envelope;
            mix[i] += breath[i];
        }
        const auto output = process(v2, mix, 513);
        require(level(breath, output, 3.24, 3.45, true) > -5 &&
                level(breath, output, 3.55, 3.75, true) > -5,
                "filter mistook a sustained breath for a broadband noise step");
        require(level(breath, output, 3.75, 4.15, true) > -16,
                "filter lost the tail of a sustained breath");

        // A louder breath with the same onset should still pass. A level
        // jump of the same size with a sharp edge is covered by checkFft.
        for (float factor : {2.0f, std::sqrt(8.0f)}) {
            auto loudMix = whiteNoise(mix.size(), 0.002f, seed);
            Audio loudBreath(breath);
            for (int i = start; i < start + duration * kRate; ++i) {
                loudBreath[i] *= factor;
                loudMix[i] += loudBreath[i];
            }
            const auto loudOutput = process(v2, loudMix, 513);
            require(level(loudBreath, loudOutput, 3.28, 4.1, true) > -7,
                    "filter learned a loud breath as a sharp noise step");
            require(level(loudMix, loudOutput, 4.55, 5.0) < -16,
                    "filter reopened steady noise after a loud breath");
        }
    }
}

void checkFftSustainedFricative(const char* v2) {
    constexpr double start = 3.0;
    constexpr double duration = 1.2;
    for (unsigned seed : {25u, 119u, 227u}) {
        auto mix = whiteNoise(6 * kRate, 0.002f, seed);
        auto source = whiteNoise(mix.size(), 1.0f, 39 * seed + 7);
        shapeNoise(source, 2500, true);
        shapeNoise(source, 4500);
        setRms(source, 0.002f * std::pow(10.0f, 2.0f / 20.0f));
        Audio fricative(mix.size());
        for (int i = 0; i < static_cast<int>(duration * kRate); ++i) {
            const double time = static_cast<double>(i) / kRate;
            const int sample = static_cast<int>(start * kRate) + i;
            const double envelope = std::min({1.0, time / 0.030, (duration - time) / 0.030});
            fricative[sample] = source[sample] * envelope;
            mix[sample] += fricative[sample];
        }
        const auto output = process(v2, mix, 513);
        require(level(fricative, output, 3.0, 3.2, true) > -3,
                "filter suppressed the onset of a sustained fricative");
        require(level(fricative, output, 3.55, 3.75, true) > -5,
                "filter learned the middle of a fricative as background");
        require(level(fricative, output, 3.95, 4.16, true) > -8,
                "filter lost the tail of a sustained fricative");
        require(level(mix, output, 4.55, 5.0) < -17,
                "filter left the prior noise floor open after a fricative");
    }
}

void checkFftMotorStep(const char* v2) {
    for (unsigned seed : {25u, 119u, 227u}) {
        auto broadband = whiteNoise(6 * kRate, 0.002f, seed);
        Audio mix(broadband.size());
        for (std::size_t i = 0; i < mix.size(); ++i) {
            const float speed = i < 3 * kRate ? 1.0f : std::sqrt(10.0f);
            broadband[i] *= speed;
            const float motor = static_cast<float>(0.006 * std::sin(2 * kPi * 187.5 * i / kRate));
            mix[i] = broadband[i] + speed * motor;
        }
        const auto output = process(v2, mix, 513);
        require(level(broadband, output, 3.7, 4.0, true) < -14,
                "filter was slow to track a broadband step with a rising motor line");
        require(level(mix, output, 5.0, 5.8) < -17,
                "filter lost steady-state suppression after a motor step");
    }
}

void checkFftSharpBreath(const char* v2) {
    constexpr double duration = 1.2;
    for (unsigned seed : {25u, 119u, 227u}) {
        auto mix = whiteNoise(6 * kRate, 0.002f, seed);
        const auto source = whiteNoise(mix.size(), 0.002f * std::sqrt(10.0f), 39 * seed + 7);
        Audio breath(mix.size());
        // An established motor can be present without changing when the breath starts.
        for (std::size_t i = 0; i < mix.size(); ++i) {
            mix[i] += static_cast<float>(0.004 * std::sin(2 * kPi * 187.5 * i / kRate));
        }
        for (int i = 0; i < static_cast<int>(duration * kRate); ++i) {
            const double time = static_cast<double>(i) / kRate;
            const int sample = 3 * kRate + i;
            const double envelope = std::min({1.0, time / 0.002, (duration - time) / 0.030});
            breath[sample] = source[sample] * envelope;
            mix[sample] += breath[sample];
        }
        const auto output = process(v2, mix, 513);
        require(level(breath, output, 3.55, 3.75, true) > -5 &&
                level(breath, output, 3.95, 4.16, true) > -8,
                "filter learned a sharp breath while an unchanged motor was running");
    }
}

void checkFftUnvoicedStart(const char* v2) {
    const auto noise = whiteNoise(5 * kRate, 0.002f, 225);
    auto source = whiteNoise(noise.size(), 1.0f, 877);
    shapeNoise(source, 2000, true);
    shapeNoise(source, 6500);
    setRms(source, 0.002f);
    for (const auto& [resume, duration] : {std::pair{0.0, 0.5}, std::pair{3.0, 0.5}, std::pair{0.0, 1.05}}) {
        auto mix = noise;
        Audio fricative(noise.size());
        const int begin = static_cast<int>(resume * kRate);
        if (begin > 0) std::fill_n(mix.begin() + begin - kRate / 2, kRate / 2, 0.0f);
        for (int i = begin; i < begin + static_cast<int>(kRate * duration); ++i) {
            const double time = static_cast<double>(i - begin) / kRate;
            fricative[i] = source[i] * std::min({1.0, (time + 0.002) / 0.008, (duration - time) / 0.015});
            mix[i] += fricative[i];
        }
        const auto output = process(v2, mix, 137);
        require(level(fricative, output, resume + 0.25, resume + 0.45, true) > -6,
                "filter learned the first fricative as background");
        if (duration > 1.0) {
            require(level(fricative, output, 0.7, 1.0, true) > -9,
                    "filter lost a long first fricative while bringing in the noise floor");
        }
        require(level(noise, output, resume + duration + 0.4, resume + duration + 0.9) < -14,
                "filter did not return to background suppression after the first fricative");
    }
}

void checkFftNoiseDrop(const char* v2) {
    for (unsigned seed : {25u, 119u, 225u, 877u}) {
        Audio noise = whiteNoise(5 * kRate, 0.002f, seed);
        auto source = whiteNoise(noise.size(), 0.002f, seed + 821);
        shapeNoise(source, 2000, true);
        shapeNoise(source, 7800);
        setRms(source, 0.002f);
        for (int i = 0; i < 3 * kRate; ++i) noise[i] *= 8;
        auto mix = noise;
        Audio fricative(noise.size());
        for (int i = 3 * kRate; i < 3 * kRate + 8640; ++i) {
            const double time = static_cast<double>(i - 3 * kRate) / kRate;
            fricative[i] = source[i] * std::min({1.0, (time + 0.002) / 0.008, (0.18 - time) / 0.012});
            mix[i] += fricative[i];
        }
        const auto output = process(v2, mix, 137);
        require(level(fricative, output, 3.03, 3.08, true) > -8,
                "filter kept suppressing a fricative after the noise floor dropped");
        require(level(noise, process(v2, noise, 137), 3.04, 3.2) < -15,
                "filter reopened background after a noise drop with no foreground");
    }
}

void checkFftSubBassVoice(const char* v2) {
    Audio mix = whiteNoise(6 * kRate, 0.0003f, 307);
    Audio rumble(mix.size());
    Audio fundamental(mix.size());
    double phase = 0;
    for (std::size_t i = kRate; i < mix.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        rumble[i] = static_cast<float>(0.03 * std::cos(2 * kPi * 30 * time));
        mix[i] += rumble[i];
        if (time < 4 || time >= 5.5) continue;
        phase += 2 * kPi * (84 + 4 * std::sin(2 * kPi * 3.2 * time)) / kRate;
        fundamental[i] = static_cast<float>(0.0018 * std::sin(phase));
        for (int h = 1; h <= 6; ++h) mix[i] += static_cast<float>(0.0018 * std::sin(h * phase) / h);
    }
    const auto output = process(v2, mix, 137);
    require(level(rumble, output, 2.5, 3.8, true) < -12, "filter retained stationary sub-bass");
    require(level(fundamental, output, 4.12, 5.4, true) > -7,
            "filter removed the fundamental of a low voice over stationary sub-bass");
}

void checkFftRumblingAirflow(const char* v2) {
    for (unsigned seed : {167u, 803u}) {
        auto airflow = whiteNoise(7 * kRate, 1.0f, seed);
        shapeNoise(airflow, 26);
        setRms(airflow, 0.0025f);
        auto noise = whiteNoise(airflow.size(), 0.00025f, seed + 1);
        auto mouth = whiteNoise(airflow.size(), 1.0f, seed + 2);
        shapeNoise(mouth, 480, true);
        shapeNoise(mouth, 1900);
        setRms(mouth, 0.0010f);
        auto mix = noise;
        Audio voice(mix.size());
        Audio suction(mix.size());
        double motorPhase = 0;
        double voicePhase = 0;
        constexpr int stop = 6 * kRate;
        for (int i = 0; i < stop; ++i) {
            const double time = static_cast<double>(i) / kRate;
            motorPhase += 2 * kPi * (55.7 + 0.16 * std::sin(2 * kPi * 0.75 * time)) / kRate;
            const double motorLevel = 0.0040 * (1.0 + 0.22 * std::sin(2 * kPi * 1.3 * time));
            noise[i] += airflow[i] + static_cast<float>(motorLevel * std::sin(motorPhase));
            if (time >= 3.2 && time < 4.6) {
                voicePhase += 2 * kPi * (82 + 4 * std::sin(2 * kPi * 2.7 * time)) / kRate;
                const double envelope = std::min({1.0, (time - 3.2) / 0.07, (4.6 - time) / 0.11});
                for (int harmonic = 1; harmonic <= 5; ++harmonic) {
                    voice[i] += static_cast<float>(0.0012 * envelope * std::sin(harmonic * voicePhase) / harmonic);
                }
            }
            if (time >= 4.9 && time < 5.3) {
                const double envelope = std::min({1.0, (time - 4.9) / 0.03, (5.3 - time) / 0.09});
                suction[i] = static_cast<float>(mouth[i] * envelope);
            }
            mix[i] = noise[i] + voice[i] + suction[i];
        }
        std::fill(mix.begin() + stop, mix.end(), 0.0f);
        const auto output = process(v2, mix, 137);
        require(level(noise, output, 2.0, 3.1) < -12, "filter retained rumbling airflow");
        require(level(voice, output, 3.4, 4.4, true) > -7, "filter suppressed a quiet low voice above a rumbling bed");
        require(level(suction, output, 4.95, 5.23, true) > -6,
                "filter suppressed a low-level mouth sound above a rumbling bed");
        require(level(noise, output, 5.42, 5.85) < -12, "filter reopened rumbling airflow after foreground");
        require(std::all_of(output.audio.begin() + stop + kRate / 5 + output.delay, output.audio.end(),
                           [](float sample) { return std::abs(sample) <= 1e-12f; }),
                "filter rumble removal rang after the source muted");
    }
}

void checkFftImpulseRecovery(const char* v2) {
    const auto noise = whiteNoise(3 * kRate, 0.002f, 225);
    const auto pulse = whiteNoise(noise.size(), 0.20f, 228);
    for (int offset : {0, 201, 397}) {
        for (int samples : {12, 48, 96, 192}) {
            auto mix = noise;
            Audio transient(noise.size());
            const int start = kRate + offset;
            for (int i = start; i < start + samples; ++i) {
                transient[i] = pulse[i];
                mix[i] += transient[i];
            }
            const auto output = process(v2, mix, 137);
            const double time = static_cast<double>(start) / kRate;
            require(level(transient, output, time, time + static_cast<double>(samples + 1) / kRate, true) > -4,
                    "filter suppressed a short isolated transient");
            require(level(noise, output, time + 0.05, time + 0.20) < -16,
                    "filter reopened background after a short isolated transient");
        }
    }
}

void addRingingPop(Audio& samples, int start, int rate) {
    for (int i = 0; i < rate / 250; ++i) {
        const double t = static_cast<double>(i) / rate;
        samples[start + i] += static_cast<float>(0.115 * std::sin(2 * kPi * 2100 * t) * std::exp(-1300 * t));
    }
    samples[start] -= 0.16f;
}

void checkFftIsolatedPop(const char* v2) {
    // A sharp impact followed by a damped resonance, then a separate
    // aspirated onset. Move the impact across both FFT and output boundaries.
    const auto background = whiteNoise(2 * kRate, 0.0005f, 342);
    const auto air = whiteNoise(background.size(), 0.015f, 343);
    for (int offset : {0, 255, 256, 511}) {
        const int start = 112 * 512 + offset;
        auto input = background;
        addRingingPop(input, start, kRate);
        const int onset = start + kRate / 8;
        for (int i = 0; i < kRate / 20; ++i) input[onset + i] += air[i];
        input[onset] += 0.16f;

        const auto output = process(v2, input, 137);
        const double time = static_cast<double>(start) / kRate;
        const double reduction = level(input, output, time, time + 0.002);
        require(reduction < -35 && reduction > -45,
                "filter missed or double-attenuated a loud isolated ringing pop");
        require(level(input, output, time + 0.125, time + 0.128, true) > -3,
                "filter suppressed an aspirated onset after a pop");
        auto quiet = input;
        for (int i = start; i < start + 192; ++i) quiet[i] *= 0.1f;
        const auto soft = process(v2, quiet, 137);
        require(level(quiet, soft, time, time + 0.002, true) > -4,
                "filter suppressed a quiet mouth click with a ringing tail");
        const auto inPlace = process(v2, input, 512, 20, kRate, true);
        require(inPlace.audio == output.audio, "filter pop reduction depends on host buffers");
        const auto bypass = process(v2, input, 137, 0);
        require(std::abs(bypass.audio[start + bypass.delay] - input[start]) < 1e-6f,
                "filter changed an isolated pop at zero strength");
    }
}

void checkFftVoiceTailPop(const char* v3) {
    auto bed = whiteNoise(2 * kRate, 0.00015f, 731);
    double phase = 0;
    for (int i = 0; i < static_cast<int>(bed.size()); ++i) {
        const double t = static_cast<double>(i) / kRate;
        phase += 2 * kPi * (155 + 8 * std::sin(2 * kPi * 2.7 * t)) / kRate;
        const double envelope = std::clamp(std::min((t - 0.64) / 0.08, (1.34 - t) / 0.12), 0.0, 1.0);
        bed[i] += 0.0009 * std::sin(2 * kPi * 310 * t) +
            0.08 * envelope * envelope * (std::sin(phase) + 0.40 * std::sin(2 * phase) +
                0.21 * std::sin(4 * phase) + 0.16 * std::sin(6 * phase));
    }
    const auto clean = process(v3, bed, 137);
    for (int offset : {0, 127, 255, 256, 384, 511}) {
        const int start = 137 * 512 + offset;
        const int length = kRate / 500;
        for (int frequency : {2100, 12300}) {
            // Both bursts are below the loud impact detector's threshold.
            // Only the isolated upper-band ringing should be attenuated.
            auto input = bed;
            Audio burst(input.size());
            for (int i = 0; i < length; ++i) {
                burst[start + i] = 0.014 * std::sin(2 * kPi * frequency * i / kRate) * std::exp(-i / 14.0);
                input[start + i] += burst[start + i];
            }
            auto output = process(v3, input, 513);
            const int voiceEnd = 134 * kRate / 100 + clean.delay;
            require(std::equal(clean.audio.begin(), clean.audio.begin() + voiceEnd, output.audio.begin()),
                    "filter changed the preceding speech while repairing a tail pop");
            for (int i = start; i < start + length; ++i) {
                output.audio[i + output.delay] -= clean.audio[i + clean.delay];
            }
            const double retained = level(burst, output, static_cast<double>(start) / kRate,
                                          static_cast<double>(start + length) / kRate, true);
            if (frequency == 12300) {
                require(retained < -12, "filter retained a quiet high-frequency pop after speech");
            } else {
                require(retained > -3, "filter suppressed a quiet mouth click after speech");
            }
        }
    }
}

void checkFftPopOverVoice(const char* v2) {
    for (const auto& [rate, hop] : {std::pair{8000, 64}, {16000, 128}, {44100, 512},
                                    {48000, 512}, {96000, 1024}, {192000, 2048}}) {
        for (float amplitude : {0.009f, 0.065f}) {
            // Use the transparent startup interval to measure damage to the
            // background and the vowel independently of the spectral mask.
            Audio clean(rate / 4);
            for (int i = 0; i < rate / 4; ++i) {
                const double phase = 2 * kPi * 143 * i / rate;
                clean[i] = amplitude * (std::sin(phase) + 0.2 * std::sin(3 * phase));
            }
            for (int offset : {0, hop / 2 - 2, hop / 2 - 1, hop / 2, hop - 2, hop - 1}) {
                const int start = 14 * hop + offset;
                auto input = clean;
                addRingingPop(input, start, rate);
                const auto output = process(v2, input, 137, 20, rate);
                const auto error = [&](int i) { return output.audio[i + output.delay] - clean[i]; };
                double power = 0;
                for (int i = start; i < start + rate / 500; ++i) power += error(i) * error(i);
                require(std::sqrt(power / (rate / 500)) < 0.021,
                        "filter missed a masked pop or cut a hole in the overlapping vowel");
                require(std::abs(error(start + 1) - error(start)) < (rate == 8000 ? 0.05f : 0.02f),
                        "filter retained the sharp edge of a masked pop");
                if (offset == hop - 1) {
                    // Reactivate with the second half of a repair pending.
                    const Audio prefix(input.begin(), input.begin() + 16 * hop);
                    const auto restarted = process(v2, input, 513, 20, rate, true, &prefix);
                    require(restarted.audio == output.audio, "filter pop repair depends on activation or host buffers");
                }
            }
        }
    }
}

void checkFftPopOverHarmonics(const char* v2) {
    // A loud upper harmonic hides the ring in first differences. Check
    // both the residual edge and the audio retained under the repair.
    Audio clean(kRate / 3);
    for (int i = 0; i < kRate / 3; ++i) {
        const double phase = 2 * kPi * 169 * i / kRate;
        clean[i] = 0.20 * std::sin(phase) + 0.08 * std::sin(5 * phase);
    }
    const auto voice = process(v2, clean, 137);
    for (int i = 0; i < kRate / 4; ++i) {
        require(std::abs(voice.audio[i + voice.delay] - clean[i]) < 1e-5f,
                "filter mistook a vocal harmonic for an impact");
    }
    constexpr int start = 14 * 512;
    auto mix = clean;
    addRingingPop(mix, start, kRate);
    const auto output = process(v2, mix, 137);
    for (int i = start - 2; i < start + 96; ++i) {
        const float delta = output.audio[i + output.delay] - output.audio[i + output.delay - 1];
        require(std::abs(delta - (clean[i] - clean[i - 1])) < 0.025f,
                "filter retained a pop or distorted a strong overlapping harmonic");
    }
}

void checkFftResonanceContinuity(const char* v2) {
    // These sources are smooth even at the voice onset. A blockwise jump
    // in the amount subtracted creates a large second difference.
    for (double hz : {50.0, 60.0}) {
        for (bool harmonics : {false, true}) {
            Audio input(4 * kRate);
            for (int i = 0; i < 4 * kRate; ++i) {
                const double t = static_cast<double>(i) / kRate;
                const double phase = 2 * kPi * hz * t;
                const double envelope = std::clamp((t - 2.66) / 0.02, 0.0, 1.0);
                const double hum = harmonics ? 0.05 * std::sin(2 * phase) + 0.04 * std::sin(3 * phase) : 0.0;
                input[i] = 0.08 * std::sin(phase) + hum + 0.15 * envelope * std::sin(2 * kPi * 143 * t);
            }
            const auto output = process(v2, input, 137);
            const auto& y = output.audio;
            for (std::size_t i = output.delay + 2; i < y.size(); ++i) {
                require(std::abs(y[i] - 2 * y[i - 1] + y[i - 2]) < 0.00065f,
                        "filter introduced a click while subtracting hum or rumble");
            }
        }
    }
}

void checkFftDriftingFanWithMouthClick(const char* v2) {
    std::array<float, 7> harmonics;
    for (std::size_t h = 0; h < harmonics.size(); ++h) {
        harmonics[h] = static_cast<float>(0.010 / std::pow(h + 1, 1.3));
    }
    for (unsigned seed : {23u, 342u, 421u}) {
        auto air = whiteNoise(6 * kRate, 1.0f, seed);
        shapeNoise(air, 60, true);
        shapeNoise(air, 700);
        setRms(air, 0.003f);
        auto hiss = whiteNoise(air.size(), 1.0f, seed + 1);
        shapeNoise(hiss, 700, true);
        shapeNoise(hiss, 6500);
        setRms(hiss, 0.0008f);
        auto jet = whiteNoise(air.size(), 1.0f, seed + 2);
        shapeNoise(jet, 1100, true);
        shapeNoise(jet, 7100);
        setRms(jet, 0.008f);

        Audio noise(air.size());
        Audio click(noise.size());
        auto mix = noise;
        constexpr int start = 4 * kRate + 201;
        constexpr int length = 336;
        double phase = 0;
        for (std::size_t i = 0; i < noise.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            phase += 2 * kPi * (143 + 0.9 * std::sin(2 * kPi * 0.8 * time)) / kRate;
            noise[i] = air[i] + hiss[i];
            for (std::size_t h = 0; h < harmonics.size(); ++h) {
                const double harmonic = h + 1;
                noise[i] += static_cast<float>(harmonics[h] * std::sin(harmonic * (phase + 0.27 * harmonic)));
            }
            if (i >= start && i < start + length) {
                const double offset = static_cast<double>(i - start);
                const double envelope = std::min({1.0, offset / 43, (length - offset) / 144});
                click[i] = static_cast<float>(jet[i] * envelope);
            }
            mix[i] = noise[i] + click[i];
        }
        const auto output = process(v2, mix, 137);
        require(level(noise, output, 2.5, 3.8) < -14, "filter retained a slightly drifting fan");
        const double onset = static_cast<double>(start) / kRate;
        require(level(click, output, onset, onset + 0.007, true) > -6,
                "filter lost a faint mouth click over a fan");
        require(level(noise, output, onset - 0.010, onset + 0.025, true) < -10,
                "filter let a faint mouth click reopen the fan");
        require(level(noise, output, 4.15, 4.5) < -14, "filter stopped tracking a fan after a mouth click");

        const auto restarted = process(v2, mix, 513, 20, kRate, true, &mix);
        require(restarted.audio == output.audio, "filter motor tracking depends on activation history or host buffers");
    }
}

void checkFftQuietBreathBesideFan(const char* v2) {
    constexpr int start = 3 * kRate;
    constexpr int length = 39 * kRate / 100;
    for (unsigned seed : {347u, 856u, 912u}) {
        auto noise = whiteNoise(6 * kRate, 0.0006f, seed);
        auto air = whiteNoise(noise.size(), 1.0f, seed + 1);
        shapeNoise(air, 80, true);
        shapeNoise(air, 930);
        setRms(air, 0.0021f);
        auto breath = whiteNoise(noise.size(), 1.0f, seed + 2);
        shapeNoise(breath, 290, true);
        shapeNoise(breath, 680);
        setRms(breath, 0.0016f);

        auto mix = noise;
        double phase = 0;
        for (std::size_t i = 0; i < mix.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            phase += 2 * kPi * (154.0 + 0.72 * std::sin(2 * kPi * 0.45 * time)) / kRate;
            noise[i] += air[i] + static_cast<float>(0.005 * std::sin(phase));
            if (i >= start && i < start + length) {
                const double offset = static_cast<double>(i - start) / kRate;
                const double envelope = std::min({1.0, offset / 0.06, (0.39 - offset) / 0.10});
                breath[i] *= static_cast<float>(envelope);
            } else {
                breath[i] = 0;
            }
            mix[i] = noise[i] + breath[i];
        }
        const auto output = process(v2, mix, 137);
        require(level(breath, output, 3.0, 3.39, true) > -10,
                "filter obscured a quiet breath next to a fan");
        require(level(noise, output, 3.0, 3.39, true) < -15,
                "filter opened the fan band during a quiet breath");
        require(level(noise, output, 3.65, 4.75) < -17,
                "filter left the floor open after a quiet breath");
    }
}

void checkFftWhisperOverWhiteNoise(const char* v2) {
    for (unsigned seed : {74u, 280u, 617u}) {
        auto noise = whiteNoise(6 * kRate, 0.002f, seed);
        auto whisper = whiteNoise(noise.size(), 1.0f, seed + 1);
        shapeNoise(whisper, 1800, true);
        shapeNoise(whisper, 3600);
        setRms(whisper, 0.0016f);
        Audio mix(noise.size());
        for (int i = 0; i < static_cast<int>(mix.size()); ++i) {
            const double t = static_cast<double>(i) / kRate - 3;
            const double envelope = std::clamp(std::min(t / 0.025, (0.45 - t) / 0.04), 0.0, 1.0);
            whisper[i] *= envelope;
            mix[i] = noise[i] + whisper[i];
        }
        const auto y = process(v2, mix, 137);
        // Evaluate the source and the noise in the same window. Good pause
        // suppression alone cannot tell us whether an onset opened every bin.
        require(level(whisper, y, 3.01, 3.06, true) > -2.3 && level(whisper, y, 3, 3.45, true) > -1.6,
                "filter thinned a soft unvoiced onset");
        require(level(noise, y, 3, 3.45, true) < -6.6, "filter passed unrelated noise under a whisper");
        require(level(noise, y, 3.50, 3.60) < -16, "filter left a noise tail after a whisper");
    }
}

std::pair<Result, Result> separateVoiceAndBackground(const char* plugin, const Audio& foreground,
                                                      const Audio& noise, float strength) {
    Audio positive(noise.size()), negative(noise.size());
    for (std::size_t i = 0; i < noise.size(); ++i) {
        positive[i] = noise[i] + foreground[i];
        negative[i] = noise[i] - foreground[i];
    }
    auto voice = process(plugin, positive, 513, strength);
    auto background = process(plugin, negative, 513, strength);
    // Both runs hear the same background. Reversing the foreground polarity
    // lets the two projections distinguish noise leakage from voice loss.
    for (std::size_t i = 0; i < noise.size(); ++i) {
        const float plus = voice.audio[i];
        const float minus = background.audio[i];
        voice.audio[i] = 0.5f * (plus - minus);
        background.audio[i] = 0.5f * (plus + minus);
    }
    return {std::move(voice), std::move(background)};
}

void checkFftNoiseUnderVoicedSpeech(const char* v2) {
    constexpr double start = 2.5;
    constexpr double end = 4.2;
    auto noise = whiteNoise(6 * kRate, 1.0f, 827);
    shapeNoise(noise, 136, true);
    shapeNoise(noise, 204);
    setRms(noise, 0.0025f);
    Audio foreground(noise.size());
    double phase = 0.0;
    for (std::size_t i = 0; i < noise.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        noise[i] += 0.0012f * std::sin(2 * kPi * 191 * time);
        if (time >= start && time < end) {
            const double envelope = std::min({1.0, (time - start) / 0.03, (end - time) / 0.09}) *
                (0.8 + 0.2 * std::cos(2 * kPi * 4.3 * time));
            phase += 2 * kPi * (225 + 7 * std::sin(2 * kPi * 2.3 * time)) / kRate;
            for (int h = 1; h <= 8; ++h) {
                foreground[i] += static_cast<float>(0.026 * envelope * std::sin(h * phase) / std::sqrt(h));
            }
        }
    }
    const auto [voice, background] = separateVoiceAndBackground(v2, foreground, noise, 20);
    require(level(noise, background, 2.70, 4.08, true) < -2.95,
            "FFT-v2 let the fan band reopen during sustained voiced speech");
    require(level(foreground, voice, 2.70, 4.08, true) > -0.55 &&
                level(foreground, voice, 2.50, 2.59, true) > -0.35,
            "FFT-v2 suppressed the voice while reducing its background");
}

void checkFftRaisedVoiceOverFan(const char* v2) {
    for (unsigned seed : {225u, 827u, 1374u}) {
        auto noise = whiteNoise(7 * kRate, 1.0f, seed);
        for (int pass = 0; pass < 3; ++pass) {
            shapeNoise(noise, 136, true);
            shapeNoise(noise, 204);
        }
        setRms(noise, 0.0008f);
        Audio foreground(noise.size());
        double phase = 0;
        for (std::size_t i = 0; i < noise.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            noise[i] += 0.0035f * std::sin(2 * kPi * 177.8 * time);
            if (time < 2.5 || time >= 5.1) continue;
            const double syllables = 0.55 + 0.45 * std::sin(2 * kPi * 2.2 * time);
            const double envelope = std::min({1.0, (time - 2.5) / 0.03, (5.1 - time) / 0.05});
            // Raise the level in the middle of the phrase while the bed stays steady.
            const double intensity = 0.011 + 0.022 * std::clamp((time - 3.65) / 0.07, 0.0, 1.0);
            phase += 2 * kPi * (224 + 18 * std::sin(2 * kPi * 2.3 * time)) / kRate;
            for (int h = 1; h <= 20; ++h) {
                const double formants = 1.2 / (1.0 + 0.2 * (h - 5) * (h - 5)) +
                                        1.0 / (1.0 + 0.15 * (h - 13) * (h - 13));
                foreground[i] += static_cast<float>(intensity * envelope * syllables *
                    (0.30 + formants) * std::sin(h * phase + 0.27 * h * h) / std::sqrt(h));
            }
        }
        for (float strength : {20.0f, 30.0f}) {
            const auto [voice, background] = separateVoiceAndBackground(v2, foreground, noise, strength);
            const double normal = level(noise, background, 2.60, 3.55, true);
            const double raised = level(noise, background, 3.80, 4.95, true);
            require(raised < -8.5 && raised < normal + 2.0,
                    "FFT-v2 reopened a steady fan when speech got louder");
            require(level(noise, background, 5.18, 5.35) < -4.0,
                    "FFT-v2 lost the learned fan floor after the stressed syllable");
            require(level(foreground, voice, 2.60, 3.55, true) > -0.6 &&
                    level(foreground, voice, 3.80, 4.95, true) > -0.6,
                    "FFT-v2 attenuated the voice while tracking the fan");
        }
    }
}

void checkFftColoredLowBandTail(const char* v2) {
    for (unsigned seed : {157u, 827u, 1374u}) {
        auto noise = whiteNoise(6 * kRate, 1.0f, seed);
        shapeNoise(noise, 92, true);
        shapeNoise(noise, 280);
        setRms(noise, 0.002f);
        auto hiss = whiteNoise(noise.size(), 0.00012f, seed + 1);
        auto breath = whiteNoise(noise.size(), 1.0f, seed + 2);
        shapeNoise(breath, 900, true);
        shapeNoise(breath, 4500);
        setRms(breath, 0.0016f);
        double phase = 0;
        for (std::size_t i = 0; i < noise.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            phase += 2 * kPi * (170 + 0.7 * std::sin(2 * kPi * time)) / kRate;
            noise[i] += hiss[i] + static_cast<float>(0.0006 * std::sin(phase));
            breath[i] *= std::clamp(std::min((time - 3.2) / 0.08, (4.3 - time) / 0.12), 0.0, 1.0);
        }
        const auto [voice, background] = separateVoiceAndBackground(v2, breath, noise, 20);
        const auto [strongVoice, strongBackground] = separateVoiceAndBackground(v2, breath, noise, 40);
        const double tail = level(noise, background, 4.55, 5.55);
        require(tail < -14, "FFT-v2 reopened a learned low-frequency bed after a breath at default strength");
        require(level(noise, strongBackground, 4.55, 5.55) < tail + 0.3,
                "FFT-v2 reopened a learned bed at stronger suppression");
        require(level(breath, voice, 3.3, 4.2, true) > -7.5 &&
                    level(breath, strongVoice, 3.3, 4.2, true) > -8.5,
                "FFT-v2 suppressed quiet breath above a low-frequency bed");
    }
}

void checkFftLowBedFeedback(const char* v2) {
    auto noise = whiteNoise(10 * kRate, 1.0f, 827);
    auto breath = whiteNoise(noise.size(), 1.0f, 832);
    for (int pass = 0; pass < 2; ++pass) {
        shapeNoise(noise, 100, true);
        shapeNoise(noise, 285);
    }
    setRms(noise, 0.002f);
    shapeNoise(breath, 850, true);
    shapeNoise(breath, 4500);
    setRms(breath, 0.0018f);
    for (std::size_t i = 0; i < noise.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        noise[i] += static_cast<float>(0.00035 * std::sin(2 * kPi * 170.6 * time));
        noise[i] *= 1.0f - std::clamp(std::min((time - 5.5) / 0.04, (6.9 - time) / 0.04), 0.0, 1.0);
        breath[i] *= std::clamp(std::min((time - 3.3) / 0.08, (4.3 - time) / 0.12), 0.0, 1.0);
    }
    const auto [voice, background] = separateVoiceAndBackground(v2, breath, noise, 20);
    require(level(noise, background, 7.12, 7.54) < -19,
            "FFT-v2 lost the learned correction when the same background returned");
    require(level(noise, background, 4.9, 5.4) < -19,
            "FFT-v2 left excessive low-band residual after learning the bed");
    require(level(breath, voice, 3.4, 4.15, true) > -6,
            "FFT-v2 mistook a quiet breath for residual low-band noise");
    const auto broadband = whiteNoise(2 * kRate, 0.002f, 155);
    require(level(broadband, process(v2, broadband, 137, 40), 1.15, 1.95) <
                level(broadband, process(v2, broadband, 137, 20), 1.15, 1.95) - 2,
            "FFT-v2 left no useful strength headroom on broadband noise");
}

void checkFftFanRamp(const char* v2) {
    for (unsigned seed : {138u, 225u, 712u}) {
        auto air = whiteNoise(6 * kRate, 1.0f, seed);
        shapeNoise(air, 100, true);
        shapeNoise(air, 1400);
        setRms(air, 0.0026f);
        auto hiss = whiteNoise(air.size(), 0.00045f, seed + 1);
        auto breath = whiteNoise(air.size(), 1.0f, seed + 2);
        shapeNoise(breath, 1300, true);
        shapeNoise(breath, 4000);
        setRms(breath, 0.0016f);
        Audio fan(air.size());
        Audio mix(air.size());
        double phase = 0;
        for (int i = 0; i < static_cast<int>(mix.size()); ++i) {
            const double t = static_cast<double>(i) / kRate;
            const double speed = std::clamp((t - 2.5) / 1.6, 0.0, 1.0);
            phase += 2 * kPi * (148 + 72 * speed) / kRate;
            for (int h = 1; h <= 5; ++h) {
                fan[i] += static_cast<float>((0.008 + 0.005 * speed) * std::sin(h * phase) / (h * h));
            }
            fan[i] += (0.7 + 1.2 * speed) * (air[i] + hiss[i]);
            breath[i] *= std::clamp(std::min((t - 3.2) / 0.04, (3.55 - t) / 0.07), 0.0, 1.0);
            mix[i] = fan[i] + breath[i];
        }
        const auto y = process(v2, mix, 513);
        require(level(fan, y, 2.8, 3.2) < -7, "filter lost a learned fan as it accelerated");
        require(level(breath, y, 3.2, 3.55, true) > -4, "filter suppressed breath during fan acceleration");
        require(level(fan, y, 3.2, 3.55, true) < -9, "filter reopened a rising fan under a breath");
        require(level(fan, y, 3.6, 4.1) < -6, "filter lost the fan after a breath");
    }
}

void checkFftStationaryPeaks(const char* v2) {
    const auto noise = whiteNoise(6 * kRate, 0.0007f, 307);
    for (double frequency : {0.0, 20.0, 30.0, 40.0, 60.0, 120.0, 937.5}) {
        Audio tone(noise.size());
        Audio mix = noise;
        for (std::size_t i = kRate; i < tone.size(); ++i) {
            tone[i] = static_cast<float>(0.015 * std::cos(2 * kPi * frequency * i / kRate));
            mix[i] += tone[i];
        }
        const auto output = process(v2, mix, 513);
        require(level(tone, output, 1.0, 1.3, true) > -5, "filter suppressed a new tonal attack");
        require(level(tone, output, 4.5, 5.5, true) < -16, "filter retained an isolated stationary peak");
    }

    for (double frequency : {120.0, 170.0, 240.0}) {
        auto mix = whiteNoise(7 * kRate, 0.0007f, 307);
        Audio fan(mix.size());
        Audio voice(mix.size());
        double voicePhase = 0;
        for (std::size_t i = kRate; i < fan.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            const double phase = 2 * kPi * frequency * time;
            for (int harmonic = 1; harmonic <= 4; ++harmonic) {
                fan[i] += static_cast<float>(0.02 / harmonic * std::sin(harmonic * phase));
            }
            if (time >= 4.0 && time < 6.0) {
                voicePhase += 2 * kPi * (113 + 13 * std::sin(2 * kPi * 3.1 * time)) / kRate;
                for (int harmonic = 1; harmonic <= 6; ++harmonic) {
                    voice[i] += static_cast<float>(0.013 / harmonic * std::sin(harmonic * voicePhase));
                }
            }
            mix[i] += fan[i] + voice[i];
        }
        const auto output = process(v2, mix, 513);
        require(level(fan, output, 1.0, 1.3, true) > -5, "filter suppressed the attack of a harmonic sound");
        require(level(fan, output, 3.2, 3.8, true) < -15, "filter retained stationary fan harmonics");
        require(level(voice, output, 4.1, 5.9, true) > -6, "filter suppressed a moving voice over fan harmonics");
        require(level(fan, output, 6.65, 6.95, true) < -15,
                "filter did not resume fan suppression promptly after speech");
    }

    Audio mix = whiteNoise(9 * kRate, 0.0013f, 403);
    Audio hum(mix.size());
    Audio voice(mix.size());
    double phase = 0;
    for (std::size_t i = 0; i < mix.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        hum[i] = static_cast<float>(0.012 * std::sin(2 * kPi * 120 * time));
        if (time >= 3.25 && time < 6.25) {
            phase += 2 * kPi * (128 + 6 * std::sin(2 * kPi * 3.1 * time)) / kRate;
            for (int harmonic = 1; harmonic <= 6; ++harmonic) {
                voice[i] += static_cast<float>(0.008 * std::sin(harmonic * phase) / harmonic);
            }
        }
        mix[i] += hum[i] + voice[i];
    }
    const auto output = process(v2, mix, 513);
    require(level(hum, output, 2, 3, true) < -16 && level(hum, output, 8, 8.9, true) < -16,
            "filter retained hum during speech gaps");
    require(level(voice, output, 3.3, 6.2, true) > -5,
            "filter suppressed a moving harmonic voice near an established hum");
}

void checkFftHarmonicHum(const char* v2) {
    const auto noise = whiteNoise(7 * kRate, 0.0007f, 307);
    for (double frequency : {50.0, 60.0}) {
        auto mix = noise;
        Audio hum(noise.size());
        Audio voice(noise.size());
        double phase = 0;
        for (std::size_t i = kRate; i < mix.size(); ++i) {
            const double time = static_cast<double>(i) / kRate;
            const double mains = 2 * kPi * frequency * time;
            hum[i] = 0.012 * std::cos(mains) + 0.007 * std::sin(2 * mains) +
                     0.004 * std::cos(3 * mains) + 0.002 * std::sin(4 * mains);
            if (time >= 3.0 && time < 5.0) {
                phase += 2 * kPi * (2 * frequency + 12 + 4 * std::sin(2 * kPi * 3.1 * time)) / kRate;
                for (int h = 1; h <= 6; ++h) voice[i] += 0.008 * std::sin(h * phase) / h;
            }
            mix[i] += hum[i] + voice[i];
        }
        std::fill(mix.begin() + 33 * kRate / 5, mix.end(), 0.0f);
        const auto output = process(v2, mix, 513);
        require(level(hum, output, 1.0, 1.3, true) > -5, "filter suppressed the start of a harmonic sound");
        require(level(hum, output, 2.0, 3.0, true) < -15 && level(hum, output, 5.7, 6.5, true) < -15,
                "filter retained harmonic mains hum");
        require(level(voice, output, 3.15, 4.9, true) > -5,
                "filter suppressed a moving voice near the mains harmonics");
        require(std::all_of(output.audio.begin() + 34 * kRate / 5 + output.delay, output.audio.end(),
                           [](float sample) { return std::abs(sample) <= 1e-12f; }),
                "filter introduced ringing after the source muted");
        if (frequency == 60.0) {
            require(process(v2, mix, 513, 20, kRate, false, &mix).audio == output.audio,
                    "filter kept mains or noise tracking state after activation");
        }
    }
}

void checkFftColoredNoiseStep(const char* v2) {
    for (unsigned seed : {52, 225, 877}) {
        const auto floor = whiteNoise(8 * kRate, 0.002f, seed);
        for (double cutoff : {250.0, 800.0, 4500.0}) {
            auto change = whiteNoise(floor.size(), 1.0f, seed + 42);
            if (cutoff == 4500) shapeNoise(change, 2500, true);
            shapeNoise(change, cutoff);
            setRms(change, 0.006f);
            auto mix = floor;
            for (std::size_t i = 3 * kRate; i < mix.size(); ++i) mix[i] += change[i];
            const auto output = process(v2, mix, 513);
            require(level(mix, output, 3.65, 4.25) < -7,
                    "filter did not track a change confined to part of the spectrum");
            if (cutoff != 250) continue;
            for (double pitch : {82.0, 120.0, 180.0}) {
                auto withVoice = mix;
                Audio voice(mix.size());
                double phase = 0;
                for (int i = 3 * kRate; i < 5 * kRate; ++i) {
                    const double time = static_cast<double>(i) / kRate;
                    phase += 2 * kPi * (pitch + 7 * std::sin(2 * kPi * 3.1 * time)) / kRate;
                    const double envelope = 0.80 + 0.20 * std::cos(2 * kPi * 1.3 * time);
                    for (int h = 1; h <= 7; ++h) voice[i] += 0.004 * envelope * std::sin(h * phase) / h;
                    withVoice[i] += voice[i];
                }
                const auto voiced = process(v2, withVoice, 513);
                require(level(voice, voiced, 3.45, 4.25, true) > -6,
                        "filter learned a low voice while tracking a noise increase");
                require(level(mix, voiced, 5.8, 6.5) < -7,
                        "filter did not resume noise tracking after speech ended");
            }
        }
    }
}

Audio softVoiceBackground(std::size_t samples, unsigned seed) {
    auto background = whiteNoise(samples, 1.0f, seed);
    shapeNoise(background, 680);
    setRms(background, 0.00007f);
    const auto hiss = whiteNoise(samples, 0.00001f, seed + 57);
    auto room = whiteNoise(samples, 1.0f, seed + 138);
    shapeNoise(room, 550, true);
    shapeNoise(room, 2100);
    setRms(room, 0.00002f);
    for (std::size_t i = 0; i < background.size(); ++i) background[i] += hiss[i] + room[i];
    return background;
}

Audio softVoiceUpperBands(std::size_t samples, unsigned seed) {
    auto detail = whiteNoise(samples, 1.0f, seed);
    shapeNoise(detail, 3100, true);
    shapeNoise(detail, 3100, true);
    shapeNoise(detail, 8500);
    setRms(detail, 0.0001f);
    return detail;
}

void checkFftSoftVoiceDetail(const char* plugin) {
    constexpr double start = 2.0;
    constexpr double duration = 1.55;
    const auto background = softVoiceBackground(5 * kRate, 8);
    auto detail = softVoiceUpperBands(background.size(), 11);
    auto mix = background;
    double phase = 0;
    for (int i = 0; i < duration * kRate; ++i) {
        const double time = static_cast<double>(i) / kRate;
        const double envelope = std::min({1.0, time / 0.025, (duration - time) / 0.23});
        const double modulation = 1.0 + 0.10 * std::sin(2 * kPi * 3.7 * time);
        phase += 2 * kPi * (139 + 8 * std::sin(2 * kPi * 3 * time)) / kRate;
        const int sample = static_cast<int>(start * kRate) + i;
        detail[sample] *= envelope * modulation;
        mix[sample] += detail[sample] + 0.008 * envelope * modulation *
            (std::sin(phase) + 0.42 * std::sin(2 * phase) + 0.37 * std::sin(3 * phase) + 0.15 * std::sin(5 * phase));
    }
    const auto output = process(plugin, mix, 513);
    require(level(detail, output, 2.55, 3.2, true) > -3,
            "filter learned the upper-band detail of a sustained soft voice as noise");
    require(level(background, output, 4.2, 4.8) < -12,
            "filter left the background open after a soft voice");
}

void checkFftForegroundAdaptation(const char* plugin, bool report) {
    constexpr double starts[] = {2.0, 4.65, 7.3, 10.0};
    constexpr double target = starts[3];
    constexpr double duration = 1.55;
    constexpr int samples = 13 * kRate;

    for (unsigned seed : {8, 1042, 8051}) {
        const auto background = softVoiceBackground(samples, seed);
        const auto detail = softVoiceUpperBands(samples, seed + 3);
        for (double vocalLevel : {0.0002, 0.0008, 0.0}) {
            auto trained = background;
            auto cold = background;
            Audio reference(samples);
            for (double start : starts) {
                double phase = 0;
                for (int i = 0; i < duration * kRate; ++i) {
                    const double time = static_cast<double>(i) / kRate;
                    const double attack = vocalLevel == 0 ? 0.27 : 0.025;
                    const double envelope = std::min({1.0, time / attack, (duration - time) / 0.23});
                    const double modulation = 1.0 + 0.10 * std::sin(2 * kPi * 3.7 * time);
                    const double pitch = 128.0 + seed % 21 + (start == target ? 5.0 : 0.0);
                    phase += 2 * kPi * (pitch + 8 * std::sin(2 * kPi * 3 * time)) / kRate;
                    const int sample = static_cast<int>(start * kRate) + i;
                    reference[sample] = detail[sample] * envelope * modulation;
                    const auto foreground = reference[sample] + vocalLevel * envelope * modulation *
                        (std::sin(phase) + 0.42 * std::sin(2 * phase) +
                         0.37 * std::sin(3 * phase) + 0.15 * std::sin(5 * phase));
                    trained[sample] += foreground;
                    if (start == target) cold[sample] += foreground;
                }
            }
            const auto untrained = process(plugin, cold, 513);
            const auto learned = process(plugin, trained, 513);
            const double coldDetail = level(reference, untrained, target + 0.62, target + 1.22, true);
            const double learnedDetail = level(reference, learned, target + 0.62, target + 1.22, true);
            const double tail = level(background, learned, target + 2.1, target + 2.7);
            if (report) {
                const char* scene = vocalLevel == 0 ? "breath" : (vocalLevel < 0.0008 ? "very_soft" : "soft");
                std::printf("%s,%u,%.3f,%.3f,%.3f\n", scene, seed, coldDetail, learnedDetail, tail);
            } else {
                require(tail < -12, "foreground learning raised the background after the phrase");
                if (vocalLevel == 0.0002) {
                    require(learnedDetail > -3 && learnedDetail > coldDetail + 2,
                            "separate weak phrases did not improve preservation of a new phrase");
                    require(process(plugin, cold, 137, 20, kRate, true, &trained).audio == untrained.audio,
                            "foreground learning leaked across activation or depended on chunk size");
                }
                if (vocalLevel == 0.0008) {
                    require(coldDetail > -3, "a new quiet voice lost its upper-band detail");
                }
                if (vocalLevel == 0) {
                    require(learnedDetail > -3 && learnedDetail > coldDetail + 2,
                            "separate unvoiced breaths did not improve preservation of a new breath");
                }
            }
            if (vocalLevel == 0.0002 && seed == 8) {
                constexpr int insertAt = 9.4 * kRate;
                constexpr int mute = 3.3 * kRate;
                constexpr int preRoll = kRate;
                constexpr double resumeTarget = target + (mute + preRoll) / static_cast<double>(kRate);
                const auto insertMute = [&](const Audio& audio) {
                    Audio resumed(audio.begin(), audio.begin() + insertAt);
                    resumed.resize(insertAt + mute);
                    resumed.insert(resumed.end(), audio.begin(), audio.begin() + preRoll);
                    resumed.insert(resumed.end(), audio.begin() + insertAt, audio.end());
                    return resumed;
                };
                const auto coldResume = process(plugin, insertMute(cold), 513);
                const auto trainedResume = process(plugin, insertMute(trained), 513);
                const auto resumedReference = insertMute(reference);
                const double before = level(resumedReference, coldResume, resumeTarget + 0.62, resumeTarget + 1.22, true);
                const double after = level(resumedReference, trainedResume, resumeTarget + 0.62, resumeTarget + 1.22, true);
                const double resumedTail = level(insertMute(background), trainedResume, resumeTarget + 2.1, resumeTarget + 2.7);
                if (report) {
                    std::printf("speech_after_mute,%u,%.3f,%.3f,%.3f\n", seed, before, after, resumedTail);
                } else {
                    require(after > before + 2 && resumedTail < -12, "digital mute erased foreground learning");
                }
            }
        }
    }
}

void checkFftRecurringNoise(const char* plugin, bool report) {
    constexpr double starts[] = {2.0, 7.4, 12.8};
    constexpr double target = starts[2];
    constexpr double duration = 3.2;
    constexpr int samples = 18 * kRate;

    for (unsigned seed : {52, 225, 877}) {
        const auto background = whiteNoise(samples, 0.002f, seed);
        auto air = whiteNoise(samples, 1.0f, seed + 42);
        shapeNoise(air, 3200, true);
        shapeNoise(air, 5100);
        setRms(air, 0.006f);
        for (bool ramp : {false, true}) {
            auto trained = background;
            auto cold = background;
            for (double start : starts) {
                for (int i = 0; i < duration * kRate; ++i) {
                    const double time = static_cast<double>(i) / kRate;
                    const double envelope = ramp ? std::min(1.0, time / 0.35) : 1.0;
                    const int sample = static_cast<int>(start * kRate) + i;
                    trained[sample] += envelope * air[sample];
                    if (start == target) cold[sample] += envelope * air[sample];
                }
            }
            const auto untrained = process(plugin, cold, 513);
            const auto learned = process(plugin, trained, 513);
            const double first = level(cold, untrained, target + 0.30, target + 0.58);
            const double again = level(cold, learned, target + 0.30, target + 0.58);
            const double coldSettled = level(cold, untrained, target + 1.25, target + 2.8);
            const double settled = level(cold, learned, target + 1.25, target + 2.8);
            if (report) {
                std::printf("%s,%u,%.3f,%.3f,%.3f\n",
                            ramp ? "noise_ramp" : "noise_step", seed,
                            ramp ? coldSettled : first, ramp ? settled : again, settled);
            } else {
                require(again <= first + 1 && settled < -9, "repeated noise was treated as foreground");
                require(ramp ? settled < coldSettled - 2 : again < first - 2,
                        "confirmed noise history did not improve adaptation to a return");
            }

            if (ramp) continue;
            Audio voice(samples);
            double phase = 0;
            for (int i = static_cast<int>((target + 0.1) * kRate); i < (target + 2.4) * kRate; ++i) {
                const double time = static_cast<double>(i) / kRate - target - 0.1;
                const double envelope = std::min({1.0, time / 0.04, (2.3 - time) / 0.19});
                phase += 2 * kPi * (132 + 11 * std::sin(2 * kPi * 2.7 * time)) / kRate;
                for (int harmonic = 1; harmonic <= 7; ++harmonic) {
                    voice[i] += 0.003 * envelope * std::sin(harmonic * phase) / harmonic;
                }
                cold[i] += voice[i];
                trained[i] += voice[i];
            }
            const auto coldOverlap = process(plugin, cold, 513);
            const auto trainedOverlap = process(plugin, trained, 513);
            const double coldVoice = level(voice, coldOverlap, target + 0.25, target + 1.7, true);
            const double trainedVoice = level(voice, trainedOverlap, target + 0.25, target + 1.7, true);
            const double afterVoice = level(cold, trainedOverlap, target + 2.5, target + 3.0);
            if (report) {
                std::printf("noise_over_voice,%u,%.3f,%.3f,%.3f\n", seed, coldVoice, trainedVoice, afterVoice);
            } else {
                require(trainedVoice > -5 && trainedVoice > coldVoice - 0.5 && afterVoice < -9,
                        "noise memory damaged overlapping voice or stopped tracking after it");
            }
        }
    }
}

void checkFftWeakOnset(const char* v2) {
    auto mix = whiteNoise(5 * kRate, 0.002f, 225);
    const auto shape = whiteNoise(mix.size(), 1.0f, 877);
    Audio fricative(mix.size());
    for (int i = 3 * kRate; i < 3 * kRate + 8640; ++i) {
        const double time = static_cast<double>(i - 3 * kRate) / kRate;
        const double envelope = std::min({1.0, time / 0.006, (0.180 - time) / 0.012});
        // First-differenced noise gives the burst more energy in the high bands.
        fricative[i] = static_cast<float>(0.000502 * envelope * (shape[i] - shape[i - 1]));
        mix[i] += fricative[i];
    }
    const auto output = process(v2, mix, 511);
    require(level(fricative, output, 3, 3.03, true) > -15, "filter lost a weak fricative onset");
    require(level(fricative, output, 3, 3.12, true) > -15, "filter lost a weak sustained fricative");
    require(level(mix, output, 2, 3) < -17, "filter opened repeatedly on steady noise");

    const auto lowRateNoise = whiteNoise(4 * kRate, 0.002f, 128);
    const auto lowRate = process(v2, lowRateNoise, 511, 20, 16000);
    require(level(lowRateNoise, lowRate, 1, 3) < -17, "filter opened repeatedly on low-rate steady noise");
}

void checkFftWhineBesideFricative(const char* v2) {
    // Include a line drifting across the half-bin boundary at 100.5 bins.
    for (double hz : {3720., 100.5 * kRate / 1024, 5560., 9760.}) {
        auto mix = whiteNoise(6 * kRate, 0.0007f, 6208);
        auto fricative = whiteNoise(mix.size(), 1.0f, 261);
        shapeNoise(fricative, hz - 1000, true);
        shapeNoise(fricative, hz + 1000);
        setRms(fricative, 0.001f);
        Audio whine(mix.size());
        double phase = 0;
        for (std::size_t i = 0; i < mix.size(); ++i) {
            const double t = static_cast<double>(i) / kRate;
            phase += 2 * kPi * (hz + 1.8 * std::sin(2 * kPi * 0.52 * t)) / kRate;
            whine[i] = static_cast<float>(0.006 * (1 + 0.16 * std::sin(2 * kPi * 1.2 * t)) * std::sin(phase));
            fricative[i] *= std::clamp(std::min((t - 4) / 0.04, (4.6 - t) / 0.1), 0., 1.);
            mix[i] += whine[i] + fricative[i];
        }
        const auto y = process(v2, mix, 137);
        require(level(whine, y, 0.05, 0.35, true) > -2, "short high note mistaken for persistent noise");
        require(level(mix, y, 2, 4) < -26, "high whine persists in pauses");
        require(level(whine, y, 4, 4.6, true) < -23, "high whine returned during fricative");
        require(level(fricative, y, 4, 4.6, true) > -2, "lost fricative beside high whine");
        require(level(mix, y, 4.8, 5.8) < -25, "background remained open after fricative");
        require(process(v2, mix, 513, 20, kRate, true, &mix).audio == y.audio,
                "whine tracker leaked across activation or depended on chunk size");
    }
}

void checkFftReconstruction(const char* v2) {
    for (int rate : {8000, 16000, 44100, 48000, 96000, 192000}) {
        auto input = whiteNoise(rate / 4, 0.025f, 38);
        // Exercise DC and Nyquist, then drain the overlap into digital silence.
        for (std::size_t i = 0; i < input.size(); ++i) input[i] += i % 2 ? 0.1f : -0.03f;
        input.resize(rate / 2, 0.0f);
        const auto y = process(v2, input, 317, 0, rate, true);
        for (std::size_t i = 0; i + y.delay < input.size(); ++i) {
            require(std::abs(y.audio[i + y.delay] - input[i]) < 1e-6f, "FFT reconstruction failed");
        }
    }
}

void checkFftStrength(const char* v2) {
    const auto noise = whiteNoise(2 * kRate, 0.002f, 155);
    const auto bypass = process(v2, noise, 137, 0);
    for (float strength : {-1.0f, -2.0f, std::numeric_limits<float>::quiet_NaN(),
                           std::numeric_limits<float>::infinity()}) {
        require(process(v2, noise, 137, strength).audio == bypass.audio,
                "filter failed to normalize an out-of-range strength to zero");
    }
    require(process(v2, noise, 137, 41).audio == process(v2, noise, 137, 40).audio,
            "filter failed to clamp strength at 40 dB");

    const auto quiet = whiteNoise(3 * kRate, 0.000009f, 225);
    require(level(quiet, process(v2, quiet, 137), 1.0, 2.5) < -15,
            "filter treated very quiet audio as a digital mute");
    const auto invalidRate = process(v2, noise, 137, 20, 0);
    require(std::all_of(invalidRate.audio.begin(), invalidRate.audio.end(), [](float sample) { return std::isfinite(sample); }),
            "filter produced invalid audio for an invalid host sample rate");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 3 && argc != 4) return 2;
    const char* pluginUnderTest = argv[2];
    try {
        if (argc == 3 && std::strcmp(argv[1], "--cold-modulation") == 0) {
            checkColdModulation(argv[2]);
            return 0;
        }
        if (argc == 3 && std::strcmp(argv[1], "--fft-v2-cold-silence") == 0) {
            pluginUnderTest = argv[2];
            checkFftV2ColdSilence(argv[2]);
            return 0;
        }
        if (argc == 3 && std::strcmp(argv[1], "--motor-airflow") == 0) {
            checkMotorAirflow(argv[2]);
            return 0;
        }
        if (argc == 3 && std::strcmp(argv[1], "--fan-reentry") == 0) {
            checkFanReentry(argv[2], 4 * kRate);
            checkFanReentry(argv[2], 3 * kRate / 2);
            checkProfileSwitch(argv[2]);
            return 0;
        }
        if (argc == 3 && std::strcmp(argv[1], "--noise-memory") == 0) {
            checkBriefProfile(argv[2]);
            checkNoiseMemory(argv[2]);
            return 0;
        }
        if (argc == 3 && (std::strcmp(argv[1], "--fft-v2-adaptation") == 0 ||
                          std::strcmp(argv[1], "--fft-v2-benchmark") == 0)) {
            const bool report = std::strcmp(argv[1], "--fft-v2-benchmark") == 0;
            if (report) std::puts("scene,seed,cold_db,trained_db,steady_background_db");
            checkFftForegroundAdaptation(argv[2], report);
            checkFftRecurringNoise(argv[2], report);
            checkFftV2MuteProfile(argv[2], report);
            return 0;
        }
        checkFft(argv[1], argv[2]);
        checkFftResume(argv[2]);
        checkFftSustainedBreath(argv[2]);
        checkFftSustainedFricative(argv[2]);
        checkFftMotorStep(argv[2]);
        checkFftSharpBreath(argv[2]);
        checkFftUnvoicedStart(argv[2]);
        checkFftNoiseDrop(argv[2]);
        checkFftSubBassVoice(argv[2]);
        checkFftRumblingAirflow(argv[2]);
        checkFftImpulseRecovery(argv[2]);
        checkFftIsolatedPop(argv[2]);
        checkFftPopOverVoice(argv[2]);
        checkFftPopOverHarmonics(argv[2]);
        checkFftResonanceContinuity(argv[2]);
        checkFftDriftingFanWithMouthClick(argv[2]);
        checkFftQuietBreathBesideFan(argv[2]);
        checkFftWhisperOverWhiteNoise(argv[2]);
        checkFftFanRamp(argv[2]);
        checkFftStationaryPeaks(argv[2]);
        checkFftHarmonicHum(argv[2]);
        checkFftColoredNoiseStep(argv[2]);
        checkFftSoftVoiceDetail(argv[2]);
        checkFftWeakOnset(argv[2]);
        checkFftWhineBesideFricative(argv[2]);
        checkFftReconstruction(argv[2]);
        checkFftStrength(argv[2]);
        const bool fftV3 = argc == 3;
        if (fftV3) checkFftVoiceTailPop(argv[2]);
        checkStreaming(argv[2], kRate, 1024, 0, fftV3);
        checkStreaming(argv[2], 8000, 128, 0, fftV3);
        checkStreaming(argv[2], 16000, 256, 0, fftV3);
        checkStreaming(argv[2], 44100, 1024, 0, fftV3);
        checkStreaming(argv[2], 96000, 2048, 0, fftV3);
        if (argc == 4) {
            checkFftNoiseUnderVoicedSpeech(argv[2]);
            checkFftRaisedVoiceOverFan(argv[2]);
            checkFftColoredLowBandTail(argv[2]);
            checkFftLowBedFeedback(argv[2]);
            pluginUnderTest = argv[3];
            checkStreaming(argv[3], kRate, 1440);
            checkStreaming(argv[3], 44100, 1353, 2);
            checkStreaming(argv[3], 96000, 2927, 2);
            checkXiphActivation(argv[3]);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s: %s\n", pluginUnderTest, error.what());
        return 1;
    }
    return 0;
}
