// SPDX-License-Identifier: MIT
// Compiled only into the lab executable. Keep the real panel, command worker,
// output synchronizer, VoiceCheck and event loop. Substitute the VR transport.
#pragma once
#include <iostream>
#include <poll.h>
#include <sstream>

inline void describeClips(const VoiceCheck& voice) {
    std::cout << "recording=" << voice.recording() << " playing=" << voice.playingId()
              << " history=" << voice.clips().size();
    if (!voice.clips().empty()) {
        const auto& c = *voice.clips().front();
        auto first = std::find_if(c.samples.begin(), c.samples.end(), [](auto s) { return s != 0; });
        std::cout << " clip=" << c.number << " frames=" << c.samples.size() << " zeros=" << first - c.samples.begin()
                  << " peak=" << c.peakDb << " known=" << c.noiseKnown << " mode=" << int(c.noiseMode)
                  << " verified=" << c.echoKnown << " ec=" << c.echo << " agc=" << c.gain
                  << " external=" << c.externalMic << " oldest=" << voice.clips().back()->number;
    }
    std::cout << std::endl;
}

// Reuse one prepared stream across the whole matrix, like the resident panel.
inline int runVoiceLab() {
    using namespace std::chrono;
    VoiceCheck voice;
    std::string command;
    int selection;
    while (std::cin >> command >> selection) {
        const auto mode = static_cast<NoiseMode>(selection);
        auto state = readMicState(false);
        if (command == "select") {
            std::cout << "error=" << int(writeNoiseMode(mode, state)) << std::endl;
            continue;
        }
        if (command != "record") return 2;
        state.devices = readAudioDevices();
        const auto deadline = steady_clock::now() + seconds(4);
        auto refresh = steady_clock::now() + milliseconds(180);
        while (!voice.prepareRecording(state, mode, true)) {
            if (steady_clock::now() >= refresh) {
                state = readMicState(false);
                state.devices = readAudioDevices();
                refresh = steady_clock::now() + milliseconds(180);
            }
            if (steady_clock::now() >= deadline) return 3;
            voice.update();
            std::this_thread::sleep_for(milliseconds(10));
        }
        if (!voice.startRecording(state, false, {}, mode)) return 4;
        const auto until = steady_clock::now() + milliseconds(405);
        while (steady_clock::now() < until) {
            voice.update();
            std::this_thread::sleep_for(milliseconds(5));
        }
        const auto previous = voice.clips().empty() ? 0 : voice.clips().front()->number;
        voice.stopRecording();
        if (voice.clips().empty() || voice.clips().front()->number <= previous) return 5;
        describeClips(voice);
    }
    return 0;
}

class LabOverlay {
    MicPanel& panel;
    VoiceCheck& voice;
    bool visible = true;
    bool submitted = false;
public:
    LabOverlay(MicPanel& panel, VoiceCheck& voice) : panel(panel), voice(voice) {}
    VrOverlay::ConnectResult connect(int, int, std::string&) { return VrOverlay::ConnectResult::Ok; }
    bool panelVisible() const { return visible; }
    void showPanel() { visible = true; }
    bool steamVrAlive() const { return true; }
    bool graphicsDeviceLost() const { return false; }
    OverlayRepair ensureOverlay(const std::function<void()>&) { return OverlayRepair::Ok; }
    void logOverlayState(const char*) {}
    bool submitThumbnail(const uint8_t*, int) { return true; }
    bool submitPanel(const uint8_t*) { return submitted = true; }
    VrOverlay::TexturePresentation presentTextures() {
        VrOverlay::TexturePresentation result;
        if (std::exchange(submitted, false)) result.panel = OverlayTexture::PresentResult::Presented;
        return result;
    }
    void shutdown() {}

    VrEvents pollEvents() {
        VrEvents events;
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (::poll(&fd, 1, 0) <= 0) return events;
        std::string line, op, key;
        if (!std::getline(std::cin, line)) {
            events.quit = true;
            return events;
        }
        std::istringstream request(line);
        request >> op;
        if (op == "status") {
            describeClips(voice);
            return events;
        }
        bool ok = true;
        if (op == "hide" || op == "show") {
            visible = op == "show";
            events.setPanelVisible(visible);
        } else {
            int code = 0;
            request >> code >> key;
            auto action = static_cast<PanelAction>(code);
            double x = 0, y = 0;
            const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            const bool slider = panel.trackCenter(action, x, y);
            ok = visible && panel.inputMatchesPresented(now) && (slider || panel.buttonCenter(action, x, y, key));
            if (ok && op == "click") {
                events.addPointer({PointerInput::Type::Move, x, y, now});
                events.addPointer({PointerInput::Type::Down, x, y, now});
                if (slider) events.addPointer({PointerInput::Type::Move, x + 100, y, now});
                if (action == PanelAction::OutputUse && key == kBuiltinSpeakerKey) {
                    // A controller can move during a click and stay inside the button.
                    y += 14;
                    events.addPointer({PointerInput::Type::Move, x, y, now});
                }
                events.addPointer({PointerInput::Type::Up, x, y, now});
            }
        }
        std::cout << "ok=" << ok << std::endl;
        return events;
    }
};
