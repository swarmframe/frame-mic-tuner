#include "../src/denoise/ladspa.h"
#include "../src/live_noise.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>

namespace {

bool check(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "%s\n", message);
    return condition;
}

}  // namespace

int main(int argc, char** argv) {
    const bool testFailures = argc == 3 && std::string_view(argv[2]) == "--failover";
    if (argc != 2 && !testFailures) return 1;
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!check(library != nullptr, library ? "" : dlerror())) return 1;
    auto describe = reinterpret_cast<const LADSPA_Descriptor* (*)(unsigned long)>(dlsym(library, "ladspa_descriptor"));
    auto selectLegacy = reinterpret_cast<LiveNoiseControl>(dlsym(library, kLiveNoiseControl));
    auto selectGraph = reinterpret_cast<LiveNoiseGraphControl>(dlsym(library, kLiveNoiseGraphControl));
    if (!check(describe && selectLegacy && selectGraph, "Could not load the live filter interface")) return 1;
    const auto& descriptor = *describe(0);
    const auto endPort = descriptor.PortNames + descriptor.PortCount;
    const auto graphPort = std::find(descriptor.PortNames, endPort, std::string_view(kLiveNoiseGraphPort));
    if (!check(graphPort != endPort, "Could not find the graph tag control")) return 1;
    const auto tagPort = static_cast<unsigned long>(graphPort - descriptor.PortNames);
    float inputGraph = 1;
    const auto select = [&](uint64_t request, uint64_t* frames) {
        return selectGraph(request, static_cast<uint16_t>(inputGraph), frames);
    };
    auto instance = descriptor.instantiate(&descriptor, 48000);
    if (!check(instance != nullptr, "Could not instantiate the live filter")) return 1;

    std::array<float, 480> input {}, output {};
    std::array<float, 6> controls {23.0f, 500.0f, 20.0f, 20.0f, 20.0f, 0.0f};
    input.fill(0.1f);
    descriptor.connect_port(instance, 0, input.data());
    descriptor.connect_port(instance, 1, output.data());
    for (size_t i = 0; i < controls.size(); ++i) descriptor.connect_port(instance, 2 + i, &controls[i]);
    descriptor.connect_port(instance, tagPort, &inputGraph);
    descriptor.activate(instance);

    uint64_t requested = 0;
    const auto run = [&](unsigned blocks) {
        for (unsigned i = 0; i < blocks; ++i) {
            descriptor.run(instance, input.size());
            // Step the non-real-time host after the callback requests a plugin.
            select(requested, nullptr);
        }
    };
    const auto silent = [&] {
        return std::all_of(output.begin(), output.end(), [](float value) { return value == 0.0f; });
    };
    const auto off = LiveNoiseRequest::make(1, 1);
    const auto fft = LiveNoiseRequest::make(6, 2);
    const auto fftV2 = LiveNoiseRequest::make(4, 3);
    const auto xiph = LiveNoiseRequest::make(5, 4);
    const auto apply = [&](LiveNoiseRequest selection) {
        requested = selection.value;
        return LiveNoiseState{select(requested, nullptr)};
    };

    if (testFailures) {
        const auto* directory = std::getenv("LADSPA_PATH");
        if (!check(directory != nullptr, "The mock filter directory was not set")) return 1;
        const std::string mockPath = std::string(directory) + "/frame-mic-fft-v2.so";
        auto* mockLibrary = dlopen(mockPath.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!check(mockLibrary != nullptr, "Could not inspect the mock plugin instances")) return 1;
        const auto instances = reinterpret_cast<unsigned (*)(unsigned*)>(dlsym(mockLibrary, "frame_mic_test_instances"));
        if (!check(instances != nullptr, "Could not count the mock plugin instances")) return 1;
        unsigned peak = 0;
        bool ok = check(instances(&peak) == 0, "The switcher eagerly instantiated its filters");
        const auto processor = reinterpret_cast<GetRecordedNoiseProcessor>(dlsym(library, kRecordedNoiseProcessor));
        std::array<int16_t, 1029> recorded {};
        recorded.front() = 8000;
        recorded.back() = 20000;
        const auto* api = processor ? processor() : nullptr;
        unsigned recordingDelay = 0;
        ok &= check(api && !api->create(directory, 2, 48000, 23, 500, 20, &recordingDelay),
                    "Recording must never create a private SteamOS RNN");
        void* recordingDsp = api ? api->create(directory, 4, 48000, 23, 500, 20, &recordingDelay) : nullptr;
        ok &= check(recordingDsp && recordingDelay == 0 &&
                        api->process(recordingDsp, recorded.data(), recorded.data(), recorded.size()) &&
                        recorded.front() == 2000 && recorded.back() == 5000,
                    "Rendering a recording lost its first or last sample or applied the wrong filter");
        if (recordingDsp) api->destroy(recordingDsp);
        const auto missing = LiveNoiseRequest::make(5, 5);
        const auto state = apply(missing);
        ok &= check(state.available(4) && state.available(3) && !state.available(5),
                        "The failover test requires two backups and a missing requested filter");
        input.fill(-0.1f);  // The FFT-v2 test filter rejects negative input.
        run(1);
        ok &= check(output.back() == -0.1f && apply(missing).active() == 1,
                    "A missing filter blocked emergency capture");
        run(30);
        ok &= check(apply(missing).active() == 3 && apply(missing).failed() == 5 && output.back() == -0.025f,
                    "A failed warmup did not hand capture to the next backup");

        descriptor.activate(instance);
        input.fill(0.1f);
        run(70);
        ok &= check(apply(missing).active() == 4, "The preferred backup did not take over");
        input.fill(-0.1f);
        run(1);
        ok &= check(output.back() == -0.1f, "An active backup failure interrupted emergency capture");
        run(30);
        ok &= check(apply(missing).active() == 3 && apply(missing).failed() == 5 && output.back() == -0.025f,
                    "An active backup failure did not hand capture to the next backup");

        descriptor.activate(instance);
        apply(fftV2);
        input.fill(0.1f);
        run(70);
        ok &= check(apply(fftV2).applied(fftV2), "The requested filter did not start before the fault");
        input.fill(-0.1f);
        run(30);
        ok &= check(apply(fftV2).active() == 3 && apply(fftV2).failed() == 4 && output.back() == -0.025f,
                    "A loaded filter that failed did not hand capture to a healthy backup");
        for (int i = 0; i < 250; ++i) {
            run(1);
            if (silent()) {
                ok &= check(false, "Retrying the failed filter interrupted the backup");
                break;
            }
        }
        input.fill(0.1f);
        run(300);
        ok &= check(apply(fftV2).applied(fftV2), "The requested filter did not return after recovering");

        input.fill(0.0f);
        run(100);
        ok &= check(silent() && apply(fftV2).applied(fftV2), "Real digital silence falsely failed the DSP");
        input.fill(0.25f);
        input.back() = 0.375f;
        run(85);
        ok &= check(apply(fftV2).active() == 3 && apply(fftV2).failed() == 4 && output.back() == 0.09375f,
                    "A DSP that emitted finite zeros over audible input did not fail over");
        input.fill(0.1f);
        run(300);
        ok &= check(apply(fftV2).applied(fftV2), "The DSP could not recover after its output went silent");

        for (int i = 0; i < 10; ++i) {
            input.fill(0.25f);
            input.back() = 0.375f;
            run(6);
            input.fill(0.0f);
            run(6);
        }
        ok &= check(apply(fftV2).active() != 4 && apply(fftV2).failed() == 4,
                    "Short utterances separated by silence failed to detect a silent DSP");

        const auto legacy = LiveNoiseRequest::make(3, 6);
        apply(legacy);
        input.fill(0.1f);
        run(50);
        input.fill(0.25f);
        input.back() = 0.375f;
        apply(fftV2);
        for (int i = 0; i < 80; ++i) {
            run(1);
            ok &= check(output.back() == 0.09375f && apply(fftV2).active() == 3,
                        "A silent candidate interrupted the working denoiser");
        }

        if (!state.available(2)) {
            descriptor.activate(instance);
            apply(missing);
            input.fill(-1.0f);  // Both backups fail while the input is below their limits.
            run(4);
            input.fill(0.1f);
            run(50);
            ok &= check(output.back() == 0.1f && apply(missing).active() == 1,
                        "All filters failed without keeping capture audible");
            run(250);
            ok &= check(apply(missing).active() == 4 && apply(missing).failed() == 5,
                        "Backups did not recover after a transient failure of all available filters");
        }

        descriptor.activate(instance);
        apply(off);
        input.fill(-0.1f);
        run(70);
        ok &= check(apply(off).applied(off) && output.back() == -0.1f,
                    "A failing standby blocked readiness for a working Off route");

        for (const auto target : {fftV2, LiveNoiseRequest::make(3, 7)}) {
            descriptor.activate(instance);
            apply(off);
            input.fill(0.1f);
            run(1);
            ok &= check(apply(off).applied(off), "Off did not start before its standby was warm");
            apply(target);
            run(1);
            ok &= check(apply(target).active() == 1 && !apply(target).applied(target) && output.back() == 0.1f,
                        "Enabling suppression with a cold standby did not preserve the outgoing signal");
            for (int i = 0; i < 70; ++i) {
                run(1);
                if (silent()) {
                    ok &= check(false, "A cold standby caused silence during an Off-to-enabled handoff");
                    break;
                }
            }
            ok &= check(apply(target).applied(target) && output.back() == 0.025f,
                        "The denoiser did not take over from Off after warming up");
        }
        descriptor.cleanup(instance);
        const auto remaining = instances(&peak);
        ok &= check(remaining == 0 && peak == 2, "The switcher retained plugins after teardown or exceeded its pool");
        if (!state.available(2)) {
            char temporary[] = "/tmp/frame-mic-live-noise-XXXXXX";
            if (!mkdtemp(temporary)) return 1;
            setenv("LADSPA_PATH", temporary, 1);
            instance = descriptor.instantiate(&descriptor, 48000);
            for (size_t i = 0; i < controls.size(); ++i) descriptor.connect_port(instance, 2 + i, &controls[i]);
            descriptor.connect_port(instance, 0, input.data());
            descriptor.connect_port(instance, 1, output.data());
            descriptor.connect_port(instance, tagPort, &inputGraph);
            descriptor.activate(instance);
            input.fill(0.1f);
            const auto recoveryRequest = LiveNoiseRequest::make(4, 8);
            apply(recoveryRequest);
            run(300);
            ok &= check(output.back() == 0.1f && apply(recoveryRequest).failed() == 4,
                        "No denoiser was installed, but capture did not recover to dry audio");
            std::filesystem::create_symlink(mockPath, std::string(temporary) + "/frame-mic-fft-v2.so");
            run(350);
            ok &= check(output.back() == 0.025f && apply(recoveryRequest).applied(recoveryRequest),
                        "Restoring a missing algorithm did not recover the existing capture stream");
            descriptor.cleanup(instance);
            std::filesystem::remove_all(temporary);
        }
        dlclose(mockLibrary);
        dlclose(library);
        return ok ? 0 : 1;
    }

    run(1);
    bool ok = check(silent(), "The unconfigured filter leaked input");
    apply(off);
    run(15);
    ok &= check(apply(off).applied(off) && output.back() == 0.1f,
                "A cold Off request must confirm readiness once it passes audio");
    run(60);
    ok &= check(apply(off).applied(off) && output.back() == 0.1f, "An explicit Off request must pass audio");
    input[0] = 0.5f;
    run(1);
    ok &= check(controls.back() == 0 && output[0] == 0.5f && output[1] == 0.1f,
                "Off is carrying the latency of an inactive denoiser");
    input[0] = 0.1f;
    apply(fft);
    run(1);
    ok &= check(apply(fft).active() == 1 && !apply(fft).applied(fft) && output.back() == 0.1f,
                "Starting a handoff changed the outgoing Off route before the denoiser was ready");
    run(135);
    ok &= check(apply(fft).applied(fft), "The FFT algorithm did not take over after warmup");
    ok &= check(controls.back() == 1024, "FFT is carrying the latency of an inactive denoiser");

    apply(off);
    run(90);
    ok &= check(apply(off).applied(off) && output.back() == 0.1f && controls.back() == 0,
                "Switching Off did not return to unfiltered, unbuffered audio");
    apply(fft);
    run(80);
    ok &= check(apply(fft).applied(fft), "Re-enabling the last filter required a second warmup");

    descriptor.activate(instance);
    apply(fft);
    run(125);
    ok &= check(silent() && !apply(fft).applied(fft), "Cold FFT audio escaped before warmup and delay");
    run(10);
    ok &= check(apply(fft).applied(fft), "The cold-start FFT never became active");

    apply(fftV2);
    run(5);
    ok &= check(apply(fftV2).active() == 6 && !apply(fftV2).applied(fftV2),
                "A healthy denoiser must stay active during warmup");
    apply(xiph);
    run(20);
    ok &= check(apply(xiph).active() == 6, "A superseded request took over");
    run(15);
    ok &= check(apply(xiph).applied(xiph), "The latest request did not take over");
    ok &= check(controls.back() == 1440, "XiphRNN did not report its native latency");
    ok &= check(!apply(xiph).applied(LiveNoiseRequest::make(5, 5)), "A stale acknowledgement matched a new request");
    ok &= check(LiveNoiseState{selectLegacy(xiph.value, nullptr)}.applied(xiph),
                "An existing filter host could not read a single graph's status");

    auto replacement = descriptor.instantiate(&descriptor, 48000);
    ok &= check(replacement && apply(xiph).applied(xiph), "Instantiating a second graph reset the selected graph");
    if (replacement) {
        descriptor.activate(replacement);
        std::array<float, 480> replacementOutput {};
        descriptor.connect_port(replacement, 0, input.data());
        descriptor.connect_port(replacement, 1, replacementOutput.data());
        float replacementGraph = 2;
        descriptor.connect_port(replacement, tagPort, &replacementGraph);
        uint64_t before = 0, after = 0;
        const auto replacementState = [&](uint64_t* frames = nullptr) {
            return LiveNoiseState{selectGraph(xiph.value, 2, frames)};
        };
        ok &= check(!replacementState(&before).applied(xiph), "A cold graph inherited another graph's acknowledgement");
        descriptor.run(instance, input.size());
        ok &= check(!replacementState(&after).applied(xiph) && after == before,
                    "A working predecessor advanced the cold graph's watchdog");

        descriptor.run(replacement, input.size());
        descriptor.run(instance, input.size());
        ok &= check(!replacementState(&after).applied(xiph) && after - before == input.size() &&
                        std::all_of(replacementOutput.begin(), replacementOutput.end(), [](float value) { return value == 0; }),
                    "An overlapping graph certified the replacement before its DSP was warm");
        for (int i = 0; i < 35; ++i) {
            descriptor.run(replacement, input.size());
            replacementState();
        }
        ok &= check(replacementState(&before).applied(xiph), "The replacement did not confirm its own warm DSP");
        descriptor.run(instance, input.size());
        ok &= check(replacementState(&after).applied(xiph) && after == before,
                    "The predecessor masked a stall after the replacement became ready");
        ok &= check(!LiveNoiseState{selectLegacy(xiph.value, nullptr)}.active(),
                    "An existing filter host received an acknowledgement with two graphs registered");

        inputGraph = replacementGraph;
        descriptor.run(instance, input.size());
        descriptor.run(replacement, input.size());
        ok &= check(!replacementState(&after).active() && after == before,
                    "Two instances with the same graph tag must leave readiness and progress unconfirmed");
        inputGraph = 1;
        descriptor.cleanup(replacement);
        run(1);
        ok &= check(apply(xiph).applied(xiph), "The original graph did not resume reporting its own status");
    }
    uint64_t processedFrames = 0;
    select(xiph.value, &processedFrames);
    run(1);
    uint64_t advancedFrames = 0;
    select(xiph.value, &advancedFrames);
    ok &= check(advancedFrames - processedFrames == input.size(), "The DSP heartbeat did not track the active instance");

    ok &= check(!apply(xiph).available(2), "SteamOS RNN must use the native source");
    {
        const auto missing = LiveNoiseRequest::make(2, 6);
        apply(missing);
        run(1);
        ok &= check(apply(missing).active() == 5 && apply(missing).failed() == 2,
                    "An unavailable mode replaced the working denoiser");
        descriptor.activate(instance);
        run(10);
        ok &= check(output.back() == 0.1f && apply(missing).active() == 1,
                    "An unavailable cold-start mode blocked emergency capture");
        run(70);
        ok &= check(apply(missing).active() == 4 && apply(missing).failed() == 2 && !apply(missing).applied(missing),
                    "An unavailable saved mode prevented a working denoiser from restoring capture");
    }

    descriptor.activate(instance);
    apply(off);
    run(15);
    input.fill(std::numeric_limits<float>::quiet_NaN());
    run(1);
    ok &= check(silent() && apply(off).applied(off), "Off did not sanitize non-finite PCM");
    descriptor.cleanup(instance);
    ok &= check(apply(off).value == 0, "The retired instance still published status");
    for (int i = 0; i < 50; ++i) {
        instance = descriptor.instantiate(&descriptor, 48000);
        if (!check(instance != nullptr, "The plugin could not be recreated")) {
            ok = false;
            break;
        }
        descriptor.activate(instance);
        descriptor.cleanup(instance);
    }
    dlclose(library);
    return ok ? 0 : 1;
}
