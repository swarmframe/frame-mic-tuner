#pragma once

#include "live_noise.h"
#include "mic_state.h"

#include <map>
#include <utility>

// Both pw-dump and the live registry feed the same route classifier.
struct NoiseRouteNode {
    std::string name;
    std::string group;
    std::string identity;
    std::string target;
    bool recorder = false;
    bool running = false;
    bool available = true;
    bool audioSource = false;
    bool stereoInput = false;
    bool stereoOutput = false;
};

struct NoiseRouteLink {
    std::string output;
    std::string input;
    bool active;
    bool paused = false;
    uint32_t outputPort = UINT32_MAX;
    uint32_t inputPort = UINT32_MAX;
};

using NoiseRouteNodes = std::map<std::string, NoiseRouteNode>;

enum class RecordingEchoMode { Off, Valve, NoAutoGain };

struct RecordingRoute {
    std::optional<NoiseMode> noiseMode;
    std::string externalSource;
    std::optional<RecordingEchoMode> echoMode;
    bool liveNoise = false;

    bool matchesRequestedNoise(NoiseMode mode, LiveNoiseRequest request, LiveNoiseState state) const {
        return noiseMode == mode && (!liveNoise || !request.value ||
            (request.mode() == static_cast<int>(mode) && state.applied(request)));
    }

    std::optional<NoiseMode> recordableNoise(NoiseMode requested, LiveNoiseRequest request, LiveNoiseState state) const {
        if (matchesRequestedNoise(requested, request, state)) return requested;
        if (liveNoise && request.value && request.mode() == static_cast<int>(requested) &&
            request.generation() == state.generation() && state.failed() == request.mode() &&
            state.active() && noiseMode == static_cast<NoiseMode>(state.active())) return noiseMode;
        return std::nullopt;
    }

    bool operator==(const RecordingRoute& other) const {
        return noiseMode == other.noiseMode && externalSource == other.externalSource && echoMode == other.echoMode;
    }
};

class RecordingRouteHistory {
public:
    void observe(std::optional<RecordingRoute> route) noexcept {
        if (!consistent_) return;
        // A later match cannot verify the samples already recorded on another or unknown route.
        if (!route) {
            consistent_ = false;
        } else if (!first_) {
            first_ = std::move(route);
        } else {
            consistent_ = first_->noiseMode == route->noiseMode && first_->externalSource == route->externalSource;
            // A change in echo cancellation still leaves the input and noise filter known.
            if (first_->echoMode != route->echoMode) first_->echoMode.reset();
        }
    }

    const std::optional<RecordingRoute>& first() const { return first_; }
    bool consistent() const { return consistent_; }
    std::optional<RecordingRoute> takeVerified() noexcept {
        return consistent_ ? std::move(first_) : std::nullopt;
    }

private:
    std::optional<RecordingRoute> first_;
    bool consistent_ = true;
};

std::optional<RecordingRoute> traceRecordingRoute(const NoiseRouteNodes& nodes,
                                                   const std::vector<NoiseRouteLink>& links,
                                                   const std::string& recorderId, int activeLiveNoise = 0);
