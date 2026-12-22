#pragma once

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
};

struct NoiseRouteLink {
    std::string output;
    std::string input;
    bool active;
    bool paused = false;
};

using NoiseRouteNodes = std::map<std::string, NoiseRouteNode>;

struct RecordingRoute {
    std::optional<NoiseMode> noiseMode;
    std::string externalSource;

    bool operator==(const RecordingRoute& other) const {
        return noiseMode == other.noiseMode && externalSource == other.externalSource;
    }
};

class RecordingRouteHistory {
public:
    void observe(std::optional<RecordingRoute> route) noexcept {
        if (!consistent_) return;
        // A later match cannot verify the samples already recorded on another or unknown route.
        consistent_ = route && (!first_ || *route == *first_);
        if (!first_) first_ = std::move(route);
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
                                                   const std::string& recorderId);
