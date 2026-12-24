// SPDX-License-Identifier: MIT
// Offline timing of the actual 48 kHz LADSPA binaries. No PipeWire session needed.
#include "denoise/ladspa.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
constexpr int kRate = 48000;
constexpr int kHop = 512;
constexpr int kRounds = 15;
constexpr int kSeconds = 7;

// Exercise the phase lock on a device without transferring recordings.
// Keep these two stress cases separate from the six required fixtures.
std::vector<float> rotorFixture(bool drifting) {
    constexpr double radians = 6.283185307179586 / kRate;
    std::vector<float> input(kSeconds * kRate);
    std::mt19937 rng(8651);
    double rotor = 0, voice = 0, wind = 0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const double t = static_cast<double>(i) / kRate;
        rotor += radians * (188 + (drifting ? 0.33 * std::sin(4.46 * t) : 0));
        voice += radians * (109 + 6 * std::sin(16.96 * t));
        const double noise = 2.0 * rng() / rng.max() - 1.0;
        wind += 0.009 * (noise - wind);
        double sample = 0.004 * std::sin(rotor) + 0.002 * std::sin(2 * rotor) + 0.001 * noise;
        if (t >= 2.5 && t < 6.0) {
            sample += 0.04 * wind;
            for (int h = 1; h <= 6; ++h) sample += 0.002 * std::sin(h * voice) / h;
        }
        input[i] = static_cast<float>(sample);
    }
    return input;
}

class Filter {
public:
    Filter(const char* version, const char* path, bool v2 = false)
        : name(version), frozenV2(v2), library(dlopen(path, RTLD_NOW | RTLD_LOCAL), dlclose) {
        if (!library) throw std::runtime_error(dlerror());
        auto describe = reinterpret_cast<const LADSPA_Descriptor* (*)(unsigned long)>(
            dlsym(library.get(), "ladspa_descriptor"));
        if (!describe || !(descriptor = describe(0)) || descriptor->PortCount != 4 ||
            !descriptor->activate || !descriptor->run || !descriptor->instantiate ||
            !descriptor->cleanup || !descriptor->connect_port || !descriptor->Label ||
            std::string(descriptor->Label) != (v2 ? "frame_mic_fft_v2" : "frame_mic_fft_v3"))
            throw std::runtime_error(std::string("Unexpected LADSPA interface in ") + path);
    }

    void measure(const char* scene, int round, std::vector<float>& input) const {
        const auto& plugin = *descriptor;
        std::unique_ptr<void, decltype(plugin.cleanup)> instance(plugin.instantiate(&plugin, kRate), plugin.cleanup);
        if (!instance) throw std::runtime_error("Filter initialization failed");
        float strength = 20, latency = -1;
        std::array<float, kHop> output{};
        plugin.connect_port(instance.get(), 1, output.data());
        plugin.connect_port(instance.get(), 2, &strength);
        plugin.connect_port(instance.get(), 3, &latency);
        plugin.activate(instance.get());
        // Frozen v2 publishes latency on its first run, v3 on activation.
        if (!frozenV2 && latency != 1024) throw std::runtime_error("Unexpected activation latency");
        using Clock = std::chrono::steady_clock;
        std::vector<double> times;
        times.reserve(input.size() / kHop);
        for (std::size_t offset = 0; offset + kHop <= input.size(); offset += kHop) {
            plugin.connect_port(instance.get(), 0, input.data() + offset);
            const auto start = Clock::now();
            plugin.run(instance.get(), kHop);
            const auto elapsed = Clock::now() - start;
            if (offset) times.push_back(std::chrono::duration<double, std::micro>(elapsed).count());
            if (latency != 1024 || !std::all_of(output.begin(), output.end(), [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("Invalid filter output or latency");
        }
        if (round < 0) return;
        const double mean = std::accumulate(times.begin(), times.end(), 0.0) / times.size();
        std::sort(times.begin(), times.end());
        const double rank = .99 * (times.size() - 1);
        const auto i = static_cast<std::size_t>(rank);
        const double p99 = times[i] + (rank - i) * (times[i + 1] - times[i]);
        std::printf("%s,%d,%s,%d,%.6f,%.6f,%.6f,%.6f\n", scene, round, name, kHop,
                    mean, p99, times.back(), mean * kRate / kHop / 1000);
    }

private:
    const char* name;
    bool frozenV2;
    std::unique_ptr<void, int (*)(void*)> library;
    const LADSPA_Descriptor* descriptor = nullptr;
};
}  // namespace

int main(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "Usage: %s V3.so V2.so CANDIDATE.so FIXTURE_DIR|--rotor\n", argv[0]);
        return 2;
    }
    try {
        const Filter original("v3", argv[1]), frozen("v2", argv[2], true), candidate("candidate", argv[3]);
        std::array<const Filter*, 3> order{&original, &frozen, &candidate};
        std::mt19937 rng(5555);
        std::puts("scene,run,version,hop,mean_us,p99_us,worst_us,ms_per_audio_second");
        const auto measure = [&](const char* scene, std::vector<float>& input) {
            for (int round = -2; round < kRounds; ++round) {
                std::shuffle(order.begin(), order.end(), rng);
                for (const Filter* filter : order) filter->measure(scene, round, input);
            }
        };
        if (std::string(argv[4]) == "--rotor") {
            for (bool drifting : {false, true}) {
                auto input = rotorFixture(drifting);
                measure(drifting ? "rotor_drift" : "rotor_fixed", input);
            }
            return 0;
        }
        for (const char* scene : {"fan", "mouth_fan", "voice_pops", "voice_purifier", "whisper_fan", "white_noise"}) {
            const auto path = std::string(argv[4]) + "/perf-" + scene + ".raw";
            std::ifstream file(path, std::ios::binary);
            std::vector<float> input(kSeconds * kRate);
            if (!file.read(reinterpret_cast<char*>(input.data()), input.size() * sizeof(float)) ||
                !std::all_of(input.begin(), input.end(), [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("Missing or invalid 48 kHz mono float32 fixture " + path);
            measure(scene, input);
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
