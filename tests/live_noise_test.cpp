#include "../src/denoise/ladspa.h"
#include "../src/live_noise.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cstdio>

namespace {

bool check(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "%s\n", message);
    return condition;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 1;
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!check(library != nullptr, library ? "" : dlerror())) return 1;
    auto describe = reinterpret_cast<const LADSPA_Descriptor* (*)(unsigned long)>(dlsym(library, "ladspa_descriptor"));
    auto select = reinterpret_cast<unsigned (*)(unsigned)>(dlsym(library, "frame_mic_live_noise"));
    if (!check(describe && select, "Could not load the live filter interface")) return 1;
    const auto& descriptor = *describe(0);
    auto instance = descriptor.instantiate(&descriptor, 48000);
    if (!check(instance != nullptr, "Could not instantiate the live filter")) return 1;

    std::array<float, 480> input {}, output {};
    std::array<float, 6> controls {23.0f, 500.0f, 20.0f, 20.0f, 20.0f, 0.0f};
    input.fill(0.1f);
    descriptor.connect_port(instance, 0, input.data());
    descriptor.connect_port(instance, 1, output.data());
    for (size_t i = 0; i < controls.size(); ++i) descriptor.connect_port(instance, 2 + i, &controls[i]);
    descriptor.activate(instance);

    const auto run = [&](unsigned blocks) {
        for (unsigned i = 0; i < blocks; ++i) descriptor.run(instance, input.size());
    };
    select(1);
    run(15);
    bool ok = check(LiveNoiseState{select(1)}.active() == 1, "The initial mode did not produce audio");
    const float latency = controls.back();
    select(6);
    run(124);
    ok &= check(LiveNoiseState{select(6)}.active() == 1, "The old algorithm stopped while the candidate warmed");
    ok &= check(std::all_of(output.begin(), output.end(), [](float value) { return value == 0.1f; }),
                "Prewarming changed the running output");
    run(3);
    ok &= check(LiveNoiseState{select(6)}.active() == 6, "The new algorithm did not take over a running filter");
    ok &= check(controls.back() == latency, "Switching changed the filter latency");

    select(4);
    run(5);
    select(5);
    run(20);
    ok &= check(LiveNoiseState{select(5)}.active() == 6, "A superseded request took over");
    run(7);
    ok &= check(LiveNoiseState{select(5)}.active() == 5, "The latest request did not take over");

    select(7);
    run(1);
    const LiveNoiseState failed {select(7)};
    ok &= check(failed.active() == 5 && failed.failed() == 7, "An unavailable mode replaced the working output");
    descriptor.cleanup(instance);
    dlclose(library);
    return ok ? 0 : 1;
}
