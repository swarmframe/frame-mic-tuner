// SPDX-License-Identifier: MIT
#include "denoise/ladspa.h"

#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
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
};

Result process(const char* plugin, const Audio& input, int chunk, float strength = 20.0f,
               int rate = kRate, bool inPlace = false) {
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
    return {inPlace ? std::move(source) : std::move(output), static_cast<int>(delay)};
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

void checkStreaming(const char* plugin, int rate, int expectedDelay) {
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
    require(a.delay == expectedDelay && max - a.audio.begin() == peak + expectedDelay, "incorrect impulse latency");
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
    for (size_t i = 0; i < input.size(); ++i) {
        const double time = static_cast<double>(i) / kRate;
        for (int h = 1; h <= 4; ++h) tone[i] += static_cast<float>(0.015 / h * std::sin(2 * kPi * time * 181 * h));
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
    require(level(tone, tones, 0, 0.5, true) > -5, "FFT-v2 suppressed a cold-start foreground tone");
    require(level(tone, tones, 9.5, 10.5, true) > -6, "FFT-v2 learned a sustained foreground tone");

    const auto fan = process(v2, stepped, 513);
    const auto previousFan = process(legacy, stepped, 513);
    require(level(stepped, fan, 4, 5) < -14 && level(stepped, fan, 4, 5) < level(stepped, previousFan, 4, 5) - 8,
            "FFT-v2 tracked a broadband noise step too slowly");
    require(level(stepped, fan, 9.5, 10.5) < -18, "FFT-v2 lost steady-state suppression");
    const auto breathNew = process(v2, breathMix, 513);
    const auto breathOld = process(legacy, breathMix, 513);
    require(level(breath, breathNew, 2.5, 2.8, true) > level(breath, breathOld, 2.5, 2.8, true) + 2,
            "FFT-v2 lost a low-level broadband attack");

    Audio low(2 * kRate);
    for (size_t i = 0; i < low.size(); ++i) low[i] = static_cast<float>(0.3 * std::sin(2 * kPi * i * 60 / kRate));
    const auto bypass = process(v2, low, 137, 0);
    const auto nearZero = process(v2, low, 137, 0.01f);
    require(level(low, nearZero, 0.5, 1.5) > -0.02, "FFT-v2 strength control cut low frequencies near zero");
    for (size_t i = 0; i + bypass.delay < low.size(); ++i) {
        require(std::abs(bypass.audio[i + bypass.delay] - low[i]) < 1e-6, "FFT-v2 zero strength did not reconstruct input");
    }
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    try {
        checkFft(argv[1], argv[2]);
        checkStreaming(argv[2], kRate, 1024);
        checkStreaming(argv[2], 16000, 256);
        checkStreaming(argv[3], kRate, 1440);
        Audio raw(4096, 0.5f);
        const auto unsupported = process(argv[3], raw, 127, 20, 44100);
        require(unsupported.delay == 0 && unsupported.audio == raw, "XiphRNN did not bypass an unsupported rate");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    return 0;
}
