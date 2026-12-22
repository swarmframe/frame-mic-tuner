#pragma once

#include "mic_state.h"

#include <map>

// Both pw-dump and the live registry feed the same route classifier.
struct NoiseRouteNode {
    std::string name;
    std::string group;
    std::string identity;
    std::string target;
    bool recorder = false;
    bool running = false;
    bool available = true;
};

struct NoiseRouteLink {
    std::string output;
    std::string input;
    bool active;
    bool paused = false;
};

using NoiseRouteNodes = std::map<std::string, NoiseRouteNode>;

std::optional<NoiseMode> traceRecordingNoise(const NoiseRouteNodes& nodes,
                                             const std::vector<NoiseRouteLink>& links,
                                             const std::string& recorderId);
