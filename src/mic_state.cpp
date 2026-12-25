// マイクの状態の読み書きの実装。
#include "mic_state.h"
#include "noise_route.h"
#include "live_noise.h"

#include "command.h"
#include "diagnostics.h"
#include "json.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <tuple>

namespace {

/** Frame のマイク（ALSA のデジタルマイク）のノード。音の通り道の出発点。 */
constexpr const char* kMicSource = "alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kBuiltinLoopbackStream = "alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kBuiltinLoopbackDevice = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kXiphRnnCapture = "frame_mic_xiphrnn_capture";
constexpr const char* kXiphRnnSource = "frame_mic_xiphrnn_source";
constexpr const char* kFftV2Capture = "frame_mic_fft_v2_capture";
constexpr const char* kFftV2Source = "frame_mic_fft_v2_source";
constexpr const char* kFftV3Capture = "frame_mic_fft_v3_capture";
constexpr const char* kFftV3Source = "frame_mic_fft_v3_source";
constexpr char kMaxNoiseSelection = '0' + static_cast<int>(NoiseMode::FftV3);
constexpr const char* kNoiseTrialKey = "frame-mic.noise-trial";
constexpr const char* kNoiseDeferredKey = "frame-mic.noise-deferred";
constexpr const char* kSerialIdentityPrefix = "serial:";
/** 通り道の終点（ここから既定のマイク alsa_loopback_device... になってアプリに届く）。 */
constexpr const char* kLoopbackStreamPrefix = "alsa_loopback_stream.alsa_input.";
/** アプリが音を取る既定のマイク。 */
constexpr const char* kLoopbackDevicePrefix = "alsa_loopback_device.alsa_input.";
/** 通り道の段の上限（ループしてもここで止める）。 */
constexpr int kMaxStages = 8;
/** wpctl で既定のマイクを指す名前（ミュートの読み書き）。 */
constexpr const char* kDefaultSource = "@DEFAULT_AUDIO_SOURCE@";

/**
 * 文字列が接頭辞で始まるか。
 * @param text 文字列
 * @param prefix 接頭辞
 * @return 始まるなら true
 */
bool startsWith(const std::string& text, const std::string& prefix) {
    return text.compare(0, prefix.size(), prefix) == 0;
}

/**
 * 文字列が接尾辞で終わるか。
 * @param text 文字列
 * @param suffix 接尾辞
 * @return 終わるなら true
 */
bool endsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/**
 * 「ノード名:ポート名」からノード名を取り出す（ポート名に ':' は入らないので最後の ':' で切る）。
 * @param port ポートの表記
 * @return ノード名
 */
std::string nodeOf(const std::string& port) {
    const size_t colon = port.rfind(':');
    return colon == std::string::npos ? port : port.substr(0, colon);
}

/**
 * フィルターのノードの接頭辞から段の種類を決める（frame-mic-tracker.lua と同じ見分け方）。
 * @param prefix 接頭辞（例: "echo_cancel"）
 * @return 段
 */
ChainStage stageOf(const std::string& prefix) {
    ChainStage stage;
    stage.name = prefix;
    if (prefix == "eq") {
        stage.kind = ChainStage::Kind::Eq;
    } else if (prefix == "frame_mic_live_noise" || customNoiseStageMode(prefix) != NoiseMode::Off) {
        stage.kind = ChainStage::Kind::SteadyNoise;
    } else if (startsWith(prefix, "echo_cancel") || startsWith(prefix, kOwnEchoStagePrefix)) {
        // Valve のエコー除去と、自動音量調整なしの方（どちらか 1 つだけが入る）
        stage.kind = ChainStage::Kind::EchoCancel;
    } else if (startsWith(prefix, "ns") || startsWith(prefix, "dsp")) {
        stage.kind = ChainStage::Kind::NoiseSuppression;
    }
    return stage;
}

std::string captureForSource(const std::string& name) {
    if (name == kBuiltinLoopbackDevice) return kBuiltinLoopbackStream;
    if (!endsWith(name, "_source")) return {};
    const std::string stage = name.substr(0, name.size() - 7);
    return stageOf(stage).kind == ChainStage::Kind::Other ? "" : stage + "_capture";
}

bool frameRouteSource(const std::string& name) {
    return name == kMicSource || !captureForSource(name).empty();
}

/**
 * 前後の空白と改行を取る。
 * @param text 文字列
 * @return 取ったもの
 */
std::string trim(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

/**
 * 既定のマイクのミュートを読む（wpctl get-volume @DEFAULT_AUDIO_SOURCE@）。
 * @param muted 読めたときの書き込み先
 * @return 読めたら true
 */
bool readMute(bool& muted) {
    const std::vector<std::string> argv = {"wpctl", "get-volume", kDefaultSource};
    const CommandResult result = runCommand(argv);
    const bool known = result.ok() && parseMute(result.out, muted);
    const char* status = known ? "readable" : result.ok() ? "invalid_response" : "command_failed";
    static thread_local DiagnosticState muteStatus;
    if (muteStatus.changed(status)) {
        diagnosticLog(known ? LOG_NOTICE : LOG_WARNING, "event=mic.mute outcome=%s detail=%s",
                      status, result.ok() ? "" : describeCommand(argv, result).c_str());
    }
    return known;
}

}  // namespace

bool parseSettingValue(const std::string& text, bool& value) {
    // "Value: true (Saved: true)" の形。一覧表示（wpctl settings）の "Value: true\t[Saved: true]" でも読める
    const size_t pos = text.find("Value: ");
    if (pos == std::string::npos) return false;
    const std::string_view rest = std::string_view(text).substr(pos + 7);
    const std::string_view token = rest.substr(0, rest.find_first_of(" \t\r\n"));
    if (token == "true") {
        value = true;
        return true;
    }
    if (token == "false") {
        value = false;
        return true;
    }
    return false;
}

namespace {
std::string settingEntry(const std::string& text, const std::string& key) {
    // wpctl 0.5.8 uses Name, and newer versions use Id.
    for (const char* prefix : {"- Id: ", "- Name: "}) {
        const std::string marker = std::string(prefix) + key + "\n";
        const size_t begin = text.find(marker);
        if (begin == std::string::npos) continue;
        const size_t end = std::min(text.find("\n- Id: ", begin + marker.size() - 1),
                                    text.find("\n- Name: ", begin + marker.size() - 1));
        return text.substr(begin, end == std::string::npos ? end : end - begin);
    }
    return {};
}

bool parseNoiseSelection(const std::string& text, int& selection) {
    const size_t pos = text.find("Value: ");
    if (pos == std::string::npos || pos + 7 >= text.size()) return false;
    const size_t start = pos + 7;
    const char value = text[start];
    if (value < '0' || value > kMaxNoiseSelection ||
        (start + 1 < text.size() && !std::isspace(static_cast<unsigned char>(text[start + 1])))) return false;
    selection = value - '0';
    return true;
}

std::optional<int> parseNoiseMax(std::string_view entry) {
    const size_t start = entry.find("\n  Default: ");
    if (start == std::string_view::npos) return std::nullopt;
    entry.remove_prefix(start + 1);
    const std::string_view spec = entry.substr(0, entry.find('\n'));
    constexpr std::string_view marker = ", Max: ";
    const size_t max = spec.find(marker);
    if (max == std::string_view::npos || spec.back() != ']') return std::nullopt;
    const auto* end = spec.data() + spec.size() - 1;
    int limit = 0;
    const auto result = std::from_chars(spec.data() + max + marker.size(), end, limit);
    if (result.ec != std::errc{} || result.ptr != end || limit < 0) return std::nullopt;
    return limit;
}
}  // namespace

bool parseSettingFromList(const std::string& text, const std::string& key, bool& value) {
    return parseSettingValue(settingEntry(text, key), value);
}

void parseLinks(const std::string& text, MicState& state) {
    state.chain.clear();
    state.users.clear();
    state.rawLinks.clear();
    state.linksKnown = false;
    state.inUse = false;

    // ノードからノードへのつながり（出力側 → 入力側）を集める。
    // 形: 行頭にポート「ノード:ポート」、続く行に「  |-> 相手のポート」（出ていく）か「  |<- 相手」（入ってくる）。
    // 同じリンクが両側に出てくるので、「|->」の行だけ使う
    std::map<std::string, std::set<std::string>> edges;
    std::istringstream in(text);
    std::string line;
    std::string currentPort;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (line[0] != ' ') {
            currentPort = trim(line);
            continue;
        }
        const std::string entry = trim(line);
        if (!startsWith(entry, "|-> ") || currentPort.empty()) continue;
        const std::string from = nodeOf(currentPort);
        const std::string to = nodeOf(trim(entry.substr(4)));
        edges[from].insert(to);
        // --print 用に、マイクの通り道に関わるリンクだけ控える（スピーカー側は出さない）
        if (from.find("Speaker") == std::string::npos && to.find("Speaker") == std::string::npos &&
            from.find("filter-chain") == std::string::npos) {
            state.rawLinks += currentPort + " -> " + trim(entry.substr(4)) + "\n";
        }
    }

    // マイクから出発して、フィルター（<名前>_capture に入り <名前>_source から出る）をたどる
    std::string current = kMicSource;
    for (int step = 0; step < kMaxStages; ++step) {
        const auto found = edges.find(current);
        if (found == edges.end()) break;
        std::string next;
        bool reachedOutput = false;
        for (const auto& to : found->second) {
            if (startsWith(to, kLoopbackStreamPrefix)) reachedOutput = true;
            if (endsWith(to, "_capture")) next = to;
        }
        if (reachedOutput) {
            state.linksKnown = true;
            break;
        }
        if (next.empty()) break;  // 途中で切れている
        const std::string prefix = next.substr(0, next.size() - 8);
        state.chain.push_back(stageOf(prefix));
        current = prefix + "_source";
    }
    if (!state.linksKnown) state.chain.clear();

    // A passive filter chain may be connected before any app is recording.
    for (const auto& edge : edges) {
        const bool fromDevice = startsWith(edge.first, kLoopbackDevicePrefix);
        if (!fromDevice && !frameRouteSource(edge.first)) continue;
        for (const auto& to : edge.second) {
            if (to == "frame-mic-tuner-capture-health" || to == "frame-mic-tuner-record-tap" ||
                to == "frame-mic-tuner-compat-health") continue;
            if (!fromDevice && (endsWith(to, "_capture") || startsWith(to, kLoopbackStreamPrefix))) continue;
            state.users.push_back(to);
        }
    }
    state.inUse = state.linksKnown && !state.users.empty();
}

namespace {
struct NoiseGraph {
    NoiseRoute route = NoiseRoute::Unknown;
    bool readable = false;
    bool preparesCapture = false;
    bool warmRequired = false;
    bool warmReady = false;
    bool probeLinked = false;
    bool voiceStandby = false;
    bool livePath = false;
    bool nativeRnnPath = false;
    bool liveCapable = false;
    bool nativeRnn = false;
    bool liveFilterAvailable = false;
    bool captureProtected = false;
    bool liveSwitching = false;
    std::string voiceTapSource;
    LiveNoiseRequest liveRequest;
    LiveNoiseState liveNoise;
    std::set<std::string> recorders;
    std::set<std::string> frameRecorders;
    std::optional<RecordingRoute> recordingRoute;
};

NoiseMode filterMode(const std::string& name) {
    if (name == kFftV2Source) return NoiseMode::FftV2;
    if (name == kFftV3Source) return NoiseMode::FftV3;
    if (name == kXiphRnnSource) return NoiseMode::XiphRnn;
    if (name == "frame_mic_denoise_source") return NoiseMode::FftLegacy;
    if (startsWith(name, "ns_") || startsWith(name, "dsp_")) return NoiseMode::Valve;
    return NoiseMode::Off;
}

NoiseGraph classifyNoiseGraph(const NoiseRouteNodes& nodes, const std::vector<NoiseRouteLink>& links,
                              NoiseMode mode, const std::string& recorderId, bool allowPausedPreparation = true,
                              int activeLiveNoise = 0, const std::string& flowingProbe = {}) {
    NoiseGraph graph;
    struct Link {
        const NoiseRouteNode* source;
        bool active;
        bool paused;
        const NoiseRouteLink* ports = nullptr;
    };
    std::multimap<std::string, std::string> idsByName;
    bool hasCapture = false;
    bool hasSource = false;
    for (const auto& [id, node] : nodes) {
        idsByName.emplace(node.name, id);
        if (node.recorder) graph.recorders.insert(node.identity);
        if (node.available) {
            hasCapture |= node.name == noisePluginNode(mode) || node.name == kLiveNoiseCapture;
            hasSource |= (filterMode(node.name) == mode && endsWith(node.name, "_source")) || node.name == kLiveNoiseSource;
        }
    }
    if (recorderId.empty() && mode != NoiseMode::Off && mode != NoiseMode::Valve && (!hasCapture || !hasSource)) {
        graph.route = NoiseRoute::Unavailable;
        return graph;
    }

    std::map<std::string, std::vector<Link>> inputs;
    for (const auto& link : links) {
        const auto from = nodes.find(link.output);
        inputs[link.input].push_back({from == nodes.end() ? nullptr : &from->second, link.active, link.paused, &link});
    }

    // Match the tracker's negotiated-port check. A mono client can have one
    // port or two if PipeWire mixes down after the link.
    const auto completeChannels = [&](const std::vector<Link>& incoming, bool allowPaused) {
        const Link* first = nullptr;
        for (const auto& link : incoming) {
            if (!link.active && !(allowPaused && link.paused)) continue;
            if (!link.source) return false;
            if (!link.ports) return true;  // Synthetic start at the public source.
            const auto destination = nodes.find(link.ports->input);
            if (destination == nodes.end()) return false;
            if (!destination->second.stereoInput &&
                !(destination->second.name == kBuiltinLoopbackStream && link.source->stereoOutput)) return true;
            if (link.ports->inputPort == UINT32_MAX || link.ports->outputPort == UINT32_MAX) return false;
            if (first) {
                return first->source == link.source && first->ports->inputPort != link.ports->inputPort &&
                       (!link.source->stereoOutput || first->ports->outputPort != link.ports->outputPort);
            }
            first = &link;
        }
        return false;
    };

    // PipeWire links end at stream boundaries. Follow each filter's matching capture stream upstream.
    struct FilterPath {
        NoiseMode noise = NoiseMode::Off;
        std::optional<RecordingEchoMode> echo = RecordingEchoMode::Off;
        bool liveNoise = false;
        std::string_view voiceTapSource;
    };
    const auto traceInputs = [&](const auto& trace, const std::vector<Link>& incoming, FilterPath downstream,
                                 int depth, bool allowPaused = false, bool preNoiseOnly = false) -> std::optional<FilterPath> {
        if (!completeChannels(incoming, allowPaused)) return std::nullopt;
        std::optional<FilterPath> commonPath;
        for (const Link& link : incoming) {
            if (!link.active && !(allowPaused && link.paused)) continue;
            const NoiseRouteNode* source = link.source;
            if (!source || !source->available) return std::nullopt;
            auto path = downstream;
            if (source->name != kMicSource) {
                if (depth == 0) return std::nullopt;
                const bool live = source->name == kLiveNoiseSource;
                if (live && activeLiveNoise == 0 && !preNoiseOnly) return std::nullopt;
                if (live && (path.liveNoise || path.noise != NoiseMode::Off)) return std::nullopt;
                path.liveNoise |= live;
                const NoiseMode filter = live ? (preNoiseOnly ? NoiseMode::Off : static_cast<NoiseMode>(activeLiveNoise))
                                              : filterMode(source->name);
                if (filter != NoiseMode::Off) {
                    if (path.noise != NoiseMode::Off) return std::nullopt;
                    path.noise = filter;
                }
                const bool customEcho = source->name == kOwnEchoNodeName;
                if (customEcho || startsWith(source->name, "echo_cancel")) {
                    if (path.echo == RecordingEchoMode::Off) {
                        path.echo = customEcho ? RecordingEchoMode::NoAutoGain : RecordingEchoMode::Valve;
                    } else {
                        path.echo.reset();
                    }
                }
                const auto [begin, end] = idsByName.equal_range(captureForSource(source->name));
                const std::vector<Link>* upstream = nullptr;
                for (auto it = begin; it != end; ++it) {
                    const NoiseRouteNode& capture = nodes.at(it->second);
                    if (!capture.available || capture.group != source->group) continue;
                    const auto found = inputs.find(it->second);
                    if (found == inputs.end() ||
                        std::none_of(found->second.begin(), found->second.end(),
                                     [allowPaused](const Link& link) {
                                         return link.active || (allowPaused && link.paused);
                                     })) continue;
                    if (upstream) return std::nullopt;
                    upstream = &found->second;
                }
                if (!upstream) return std::nullopt;
                if (live || filter != NoiseMode::Off || source->name == kBuiltinLoopbackDevice) {
                    std::string_view tapSource;
                    for (const auto& input : *upstream) {
                        if (!input.active && !(allowPaused && input.paused)) continue;
                        if (!input.source || (!tapSource.empty() && tapSource != input.source->name)) {
                            tapSource = {};
                            break;
                        }
                        tapSource = input.source->name;
                    }
                    path.voiceTapSource = tapSource;
                }
                const auto traced = trace(trace, *upstream, path, depth - 1, allowPaused, preNoiseOnly);
                if (!traced) return std::nullopt;
                path = *traced;
            }
            if (!commonPath) {
                commonPath = path;
            } else {
                if (commonPath->noise != path.noise || commonPath->liveNoise != path.liveNoise) return std::nullopt;
                if (commonPath->echo != path.echo) commonPath->echo.reset();
                if (commonPath->voiceTapSource != path.voiceTapSource) commonPath->voiceTapSource = {};
            }
        }
        return commonPath;
    };

    if (!recorderId.empty()) {
        const auto recorder = nodes.find(recorderId);
        const auto input = inputs.find(recorderId);
        if (recorder == nodes.end() || !recorder->second.recorder || input == inputs.end()) return graph;
        if (const auto path = traceInputs(traceInputs, input->second, {}, kMaxStages)) {
            graph.recordingRoute = RecordingRoute{path->noise, {}, path->echo, path->liveNoise};
            return graph;
        }
        // Accept bypass only when all active channels come directly from the same external source.
        const NoiseRouteNode* external = nullptr;
        for (const Link& link : input->second) {
            if (!link.active) continue;
            if (!link.source || !link.source->available || !link.source->audioSource ||
                frameRouteSource(link.source->name) || (external && external != link.source)) return graph;
            external = link.source;
        }
        if (external) graph.recordingRoute = RecordingRoute{std::nullopt, external->name, std::nullopt};
        return graph;
    }

    std::set<std::string_view> frameSourceIdentities;
    for (const auto& [id, node] : nodes) {
        if (!captureForSource(node.name).empty()) frameSourceIdentities.insert(node.identity);
    }
    bool verified = false;
    for (const auto& [id, recorder] : nodes) {
        if (!recorder.recorder) continue;
        const auto found = inputs.find(id);
        if (found == inputs.end()) {
            // A running stream can briefly have no links while WirePlumber reconnects it.
            if (recorder.running && (recorder.target.empty() || !captureForSource(recorder.target).empty() ||
                                     frameSourceIdentities.count(kSerialIdentityPrefix + recorder.target))) {
                graph.frameRecorders.insert(recorder.identity);
            }
            continue;
        }
        const auto& links = found->second;
        // An idle client can keep its links while paused. A running client with
        // no active links may still be reconnecting.
        if (!recorder.running && std::none_of(links.begin(), links.end(), [](const Link& link) { return link.active; })) {
            if (std::any_of(links.begin(), links.end(), [](const Link& link) { return link.paused; })) {
                graph.recorders.erase(recorder.identity);
            }
            continue;
        }
        const bool hasActiveInput = std::any_of(links.begin(), links.end(), [](const Link& link) {
            return link.active && link.source;
        });
        const bool recordsFrame = std::any_of(links.begin(), links.end(), [hasActiveInput](const Link& link) {
            return (link.active || !hasActiveInput) && link.source && !captureForSource(link.source->name).empty();
        });
        if (!recordsFrame) {
            // An active input elsewhere means this recorder is no longer waiting for Frame.
            if (hasActiveInput) graph.recorders.erase(recorder.identity);
            continue;
        }
        graph.frameRecorders.insert(recorder.identity);
        const auto path = traceInputs(traceInputs, links, {}, kMaxStages);
        verified |= path && path->noise == mode;
    }
    // One complete Frame recording path confirms the shared filter. A second
    // recorder may still be reconnecting or using a different path.
    graph.route = verified ? NoiseRoute::Active :
                  graph.frameRecorders.empty() ? NoiseRoute::Idle : NoiseRoute::Unfiltered;
    const auto [begin, end] = idsByName.equal_range(kBuiltinLoopbackDevice);
    if (begin != end && std::next(begin) == end) {
        const std::vector<Link> upstream {{&nodes.at(begin->second), true, false}};
        const auto path = traceInputs(traceInputs, upstream, {}, kMaxStages, allowPausedPreparation);
        graph.livePath = path && path->liveNoise;
        graph.nativeRnnPath = path && !path->liveNoise && path->noise == NoiseMode::Valve;
        const auto probe = inputs.find(flowingProbe);
        if (path && probe != inputs.end() && completeChannels(probe->second, false)) {
            graph.probeLinked = std::all_of(probe->second.begin(), probe->second.end(), [&](const Link& link) {
                return !link.active || link.source == upstream.front().source;
            });
        }
        if (path) graph.voiceTapSource = path->voiceTapSource;
        else if (activeLiveNoise == 0) {
            const auto tap = traceInputs(traceInputs, upstream, {}, kMaxStages, allowPausedPreparation, true);
            if (tap && tap->liveNoise) graph.voiceTapSource = tap->voiceTapSource;
        }
        if (graph.route == NoiseRoute::Idle && path && path->noise == mode) graph.route = NoiseRoute::Prepared;
    }
    return graph;
}

NoiseGraph parseNoiseGraph(const std::string& dump, NoiseMode mode, const std::string& recorderId = {}) {
    JsonValue root;
    std::string error;
    if (!parseJson(dump, root, error) || root.type != JsonValue::Type::Array) return {};

    NoiseRouteNodes nodes;
    bool deferred = false;
    bool preparesCapture = false;
    bool warmRequested = false;
    bool keepWarm = false;
    bool internalDefault = false;
    std::string epoch;
    std::string captureStatus;
    std::string flowingProbe;
    std::string probeEpoch;
    bool voiceStandby = false;
    LiveNoiseState liveNoise;
    LiveNoiseRequest liveRequest;
    bool liveNode = false;
    bool liveCapture = false;
    bool liveCapable = false;
    bool nativeRnn = false;
    bool captureProtected = false;
    for (const JsonValue& object : root.items) {
        const JsonValue* id = object.get("id");
        const JsonValue* type = object.get("type");
        if (!id || !id->isNumber() || !type) continue;
        if (type->text == "PipeWire:Interface:Metadata") {
            const JsonValue* props = object.get("props");
            const JsonValue* name = props ? props->get("metadata.name") : nullptr;
            const JsonValue* entries = object.get("metadata");
            if (!name || !entries) continue;
            const std::string selection = std::to_string(static_cast<int>(mode));
            for (const JsonValue& entry : entries->items) {
                const JsonValue* subject = entry.get("subject");
                const JsonValue* key = entry.get("key");
                const JsonValue* value = entry.get("value");
                if (!subject || !subject->isNumber() || subject->number != 0 || !key || !value) continue;
                if (name->text == "sm-settings" && key->text == kNoiseDeferredKey &&
                    (value->isNumber() || value->isString()) && value->text == selection) deferred = true;
                if (name->text == "sm-settings" && key->text == "frame-mic.keep-warm") {
                    keepWarm = value->boolean || value->text == "true";
                }
                if (name->text == "default" && key->text == "default.audio.source") {
                    const JsonValue* source = value->get("name");
                    internalDefault = source && source->text == kBuiltinLoopbackDevice;
                }
                if (name->text == "filters" && key->text == "frame-mic.capture-warm" &&
                    (value->boolean || value->text == "true")) warmRequested = true;
                if (name->text == "filters" && key->text == "frame-mic.capture-epoch" && value->isString()) {
                    epoch = value->text;
                }
                if (name->text == "filters" && key->text == "frame-mic.capture-status" && value->isString()) {
                    captureStatus = value->text;
                }
                if (name->text == "filters" && key->text == kLiveNoiseState) liveNoise = LiveNoiseState::parse(value->text);
                if (name->text == "filters" && key->text == kLiveNoiseRequest) liveRequest = LiveNoiseRequest::parse(value->text);
            }
        }
        const JsonValue* info = object.get("info");
        if (type->text == "PipeWire:Interface:Client" && info) {
            const JsonValue* props = info->get("props");
            const JsonValue* preflight = props ? props->get("frame-mic.capture-preflight") : nullptr;
            preparesCapture |= preflight && (preflight->boolean || preflight->text == "true");
            const JsonValue* protection = props ? props->get("frame-mic.capture-protected") : nullptr;
            const JsonValue* native = props ? props->get("frame-mic.native-rnn") : nullptr;
            nativeRnn |= native && (native->boolean || native->text == "true");
            captureProtected |= protection && (protection->boolean || protection->text == "true");
        }
        if (type->text != "PipeWire:Interface:Node" || !info) continue;
        const JsonValue* props = info->get("props");
        const JsonValue* name = props ? props->get("node.name") : nullptr;
        if (!name || !name->isString()) continue;
        const JsonValue* mediaClass = props->get("media.class");
        const JsonValue* virtualNode = props->get("node.virtual");
        const JsonValue* group = props->get("node.link-group");
        const JsonValue* serial = props->get("object.serial");
        const JsonValue* target = props->get("target.object");
        const JsonValue* state = info->get("state");
        if (name->text == "frame-mic-tuner-capture-health" && state && state->text == "running" &&
            virtualNode && (virtualNode->boolean || virtualNode->text == "true")) {
            const JsonValue* warm = props->get("frame-mic.capture-warm");
            const JsonValue* health = props->get("frame-mic.capture-health");
            if (warm && (warm->boolean || warm->text == "true") && health && health->text == "flowing") {
                flowingProbe = id->text;
                const JsonValue* confirmed = props->get("frame-mic.capture-epoch");
                probeEpoch = confirmed && confirmed->isString() ? confirmed->text : "";
            }
        }
        const JsonValue* standby = props->get("frame-mic.voice-standby");
        const bool voiceStandbyNode = standby && (standby->boolean || standby->text == "true");
        voiceStandby |= voiceStandbyNode && name->text == "frame-mic-tuner-record";
        const bool recorder = !voiceStandbyNode && mediaClass && mediaClass->text == "Stream/Input/Audio" &&
                              !(virtualNode && (virtualNode->boolean || virtualNode->text == "true"));
        const std::string identity = serial ? kSerialIdentityPrefix + serial->text : id->text;
        const bool available = !state || state->text != "error";
        liveCapture |= available && name->text == kLiveNoiseCapture;
        if (available && name->text == kLiveNoiseSource) {
            liveNode = true;
            const auto* protocol = props->get("frame-mic.live-noise.protocol");
            liveCapable |= protocol && protocol->text == "2";
        }
        const auto* inputPorts = info->get("n-input-ports");
        const auto* outputPorts = info->get("n-output-ports");
        nodes.emplace(id->text, NoiseRouteNode{name->text, group ? group->text : "", identity,
                                               target ? target->text : "", recorder,
                                               state && state->text == "running", available,
                                               mediaClass && mediaClass->text == "Audio/Source",
                                               inputPorts && inputPorts->number == 2,
                                               outputPorts && outputPorts->number == 2});
    }

    std::vector<NoiseRouteLink> links;
    std::set<std::string> activeLinkSerials;
    for (const JsonValue& object : root.items) {
        const JsonValue* type = object.get("type");
        const JsonValue* info = object.get("info");
        if (!type || type->text != "PipeWire:Interface:Link" || !info) continue;
        const JsonValue* state = info->get("state");
        const JsonValue* input = info->get("input-node-id");
        const JsonValue* output = info->get("output-node-id");
        if (!state || !input || !output) continue;
        const auto portId = [&](const char* key) -> uint32_t {
            const auto* port = info->get(key);
            return port && port->isNumber() && port->number >= 0 && port->number < UINT32_MAX
                ? static_cast<uint32_t>(port->number) : UINT32_MAX;
        };
        links.push_back({output->text, input->text, state->text == "active", state->text == "paused",
                         portId("output-port-id"), portId("input-port-id")});
        const JsonValue* props = info->get("props");
        const JsonValue* serial = props ? props->get("object.serial") : nullptr;
        if (!serial) serial = object.get("id");
        if (links.back().active && serial) activeLinkSerials.insert(serial->text);
    }
    const bool warmRequired = epoch.empty() ? warmRequested || (keepWarm && internalDefault) : epoch != "disabled";
    if (!liveNode) liveNoise = {};
    NoiseGraph graph = classifyNoiseGraph(nodes, links, mode, recorderId, !warmRequired, liveNoise.active(), flowingProbe);
    graph.liveNoise = liveNoise;
    graph.liveRequest = liveRequest;
    graph.captureProtected = captureProtected;
    graph.nativeRnn = nativeRnn;
    graph.liveCapable = captureProtected || liveCapable || liveNoise.available(static_cast<int>(NoiseMode::Off));
    graph.liveFilterAvailable = liveNode && liveCapture &&
        (liveCapable || (!captureProtected && liveNoise.available(static_cast<int>(NoiseMode::Off))));
    graph.liveSwitching = captureStatus == "switching" && !liveNoise.applied(liveRequest);
    graph.readable = true;
    graph.preparesCapture = preparesCapture;
    graph.warmRequired = warmRequired;
    graph.voiceStandby = voiceStandby;
    // Warmth describes usable audio on this topology. The caller verifies the
    // selected mode separately before recording or saving a change.
    const bool liveFlow = graph.livePath && liveNoise.active() &&
        (captureStatus == "switching" || captureStatus == "failed");
    if (warmRequired && warmRequested && graph.probeLinked &&
        (captureStatus.empty() || captureStatus == "ready" || captureStatus == "fallback" || liveFlow)) {
        if (epoch.empty()) {
            // A previous tracker can still report a flowing probe during an upgrade.
            graph.warmReady = graph.route == NoiseRoute::Prepared || graph.route == NoiseRoute::Active;
        } else if (epoch == probeEpoch) {
            // The tracker includes mode, generation and the active link serials.
            const std::string prefix = std::to_string(static_cast<int>(mode)) + "/";
            if (graph.livePath || startsWith(epoch, prefix)) {
                const size_t serialStart = epoch.find('/', prefix.size());
                graph.warmReady = serialStart != std::string::npos && serialStart + 1 < epoch.size();
                size_t start = serialStart + 1;
                while (graph.warmReady && start < epoch.size()) {
                    const size_t end = epoch.find(',', start);
                    graph.warmReady = activeLinkSerials.count(epoch.substr(start, end - start)) != 0;
                    if (end == std::string::npos) break;
                    start = end + 1;
                }
            }
        }
    }
    if (graph.route == NoiseRoute::Prepared && warmRequired && !graph.warmReady) graph.route = NoiseRoute::Idle;
    if (deferred && graph.route != NoiseRoute::Unavailable) graph.route = NoiseRoute::Deferred;
    return graph;
}

NoiseGraph readNoiseGraph(NoiseMode mode) {
    const std::vector<std::string> argv = {"pw-dump"};
    const CommandResult graph = runCommand(argv, 300, kPipeWireGraphOutputLimit);
    static thread_local DiagnosticState graphOutput;
    const bool limited = graph.status == CommandResult::Status::OutputLimit;
    if (graphOutput.changed(limited ? "limited" : "within_limit") && limited) {
        diagnosticLog(LOG_WARNING, "event=mic.graph_read outcome=output_limit detail=%s",
                      describeCommand(argv, graph).c_str());
    }
    return graph.ok() ? parseNoiseGraph(graph.out, mode) : NoiseGraph{};
}
}  // namespace

NoiseRoute parseNoiseRoute(NoiseMode mode, const std::string& dump) { return parseNoiseGraph(dump, mode).route; }

std::optional<NoiseMode> parseRecordingNoiseMode(const std::string& dump, uint32_t recorderId) {
    const auto route = parseNoiseGraph(dump, NoiseMode::Off, std::to_string(recorderId)).recordingRoute;
    return route ? route->noiseMode : std::nullopt;
}

std::optional<RecordingRoute> traceRecordingRoute(const NoiseRouteNodes& nodes,
                                                   const std::vector<NoiseRouteLink>& links,
                                                   const std::string& recorderId, int activeLiveNoise) {
    return classifyNoiseGraph(nodes, links, NoiseMode::Off, recorderId, false, activeLiveNoise).recordingRoute;
}

bool parseMute(const std::string& text, bool& muted) {
    // "Volume: 1.00" か "Volume: 1.00 [MUTED]"（1 行だけ）。音量の数字が無いものは読めない扱い
    const std::string line = trim(text.substr(0, text.find('\n')));
    const std::string prefix = "Volume: ";
    if (!startsWith(line, prefix) || line.size() == prefix.size() ||
        !std::isdigit(static_cast<unsigned char>(line[prefix.size()]))) {
        return false;
    }
    const size_t numberEnd = line.find(' ', prefix.size());
    const std::string rest = numberEnd == std::string::npos ? "" : trim(line.substr(numberEnd));
    if (rest.empty()) {
        muted = false;
        return true;
    }
    if (rest == "[MUTED]") {
        muted = true;
        return true;
    }
    return false;  // 知らない印
}

Autostart parseAutostart(const std::string& text) {
    const std::string first = trim(text.substr(0, text.find('\n')));
    if (first == "not-found") return Autostart::Missing;
    if (first == "disabled") return Autostart::Disabled;
    if (startsWith(first, "enabled")) return Autostart::Enabled;  // enabled / enabled-runtime
    return Autostart::Unknown;  // masked・static など（このアプリでは使わない形）
}

namespace {
void finishMicSettings(MicState& state, int deferred) {
    if (!state.steadyKnown) state.steady = false;
    if (!state.gainKnown) state.gain = true;
    // 一定の雑音を消す・自動音量調整だけが無い = 入れたあと Frame をまだ再起動していない（WirePlumber が前の
    // 90-frame-mic.conf のまま）。ほかの 2 つは使えるので、失敗にはしない
    state.gainMissing = state.echoKnown && state.nsKnown && !state.gainKnown;
    // 0.4.0 から更新して再起動する前は、frame-mic.steady-noise は 0.4.0 の tracker が知っていても、install.sh が
    // frame-mic.auto-gain を見て「一定の雑音を消す」のサービスを止めている。押しても効かないので、まだ無い扱いにする
    state.steadyLeftOn = false;
    if (state.gainMissing) {
        // 0.4.0 でオンにしたまま残っている印（声以外を消す・オフを選んだら、こちらもオフに書いておく。再起動したあと
        // 両方のノイズ除去が入らないように）
        state.steadyLeftOn = state.steadyKnown && state.steady;
        state.steadyKnown = false;
        state.steady = false;
    }
    state.steadyMissing = state.echoKnown && state.nsKnown && !state.steadyKnown;
    state.noiseRoute = deferred == static_cast<int>(state.noiseMode()) ? NoiseRoute::Deferred : NoiseRoute::Unknown;
    state.readError = state.echoKnown && state.nsKnown ? MicError::None : MicError::NotInstalled;
}

using SettingsEntries = std::map<std::string, const JsonValue*>;

bool collectSettingsEntries(const JsonValue& metadata, SettingsEntries& entries) {
    const JsonValue* rows = metadata.get("metadata");
    if (!rows || rows->type != JsonValue::Type::Array) return false;
    for (const JsonValue& row : rows->items) {
        const JsonValue* subject = row.get("subject");
        const JsonValue* key = row.get("key");
        const JsonValue* value = row.get("value");
        if (subject && subject->isNumber() && subject->number == 0 && key && key->isString() &&
            startsWith(key->text, "frame-mic.") && (!value || !entries.emplace(key->text, value).second)) return false;
    }
    return true;
}

const JsonValue* settingValue(const SettingsEntries& entries, const char* key) {
    const auto found = entries.find(key);
    return found == entries.end() ? nullptr : found->second;
}

bool readSettingsBool(const SettingsEntries& entries, const char* key, bool& result) {
    const auto* value = settingValue(entries, key);
    if (!value || !value->isBool()) return false;
    result = value->boolean;
    return true;
}

std::optional<int> settingsInt(const JsonValue* value) {
    if (!value || !value->isNumber() || value->number < 0 || value->number > INT_MAX ||
        std::trunc(value->number) != value->number) return std::nullopt;
    return static_cast<int>(value->number);
}

bool readSettingsSelection(const SettingsEntries& entries, const char* key, int& result) {
    const auto value = settingsInt(settingValue(entries, key));
    if (!value || *value > kMaxNoiseSelection - '0') return false;
    result = *value;
    return true;
}
}  // namespace

void parseSettingsList(const std::string& text, MicState& state) {
    const std::string mode = settingEntry(text, kNoiseModeKey);
    const std::string trial = settingEntry(text, kNoiseTrialKey);
    state.noiseSelection = 0;
    state.hasNoiseSelector = parseNoiseSelection(mode, state.noiseSelection);
    state.noiseModeMax = parseNoiseMax(mode);
    int trialSelection = 0;
    state.hasNoiseTrial = parseNoiseSelection(trial, trialSelection);
    state.noiseTrialMax = parseNoiseMax(trial);
    state.echoKnown = parseSettingFromList(text, kEchoCancelKey, state.echo);
    state.nsKnown = parseSettingFromList(text, kNoiseSuppressionKey, state.ns);
    state.steadyKnown = parseSettingFromList(text, kSteadyNoiseKey, state.steady);
    state.gainKnown = parseSettingFromList(text, kAutoGainKey, state.gain);
    int deferred = 0;
    state.hasNoiseDeferral = parseNoiseSelection(settingEntry(text, kNoiseDeferredKey), deferred);
    finishMicSettings(state, deferred);
}

bool parseSettingsDump(const std::string& dump, MicState& state) {
    JsonValue root;
    std::string error;
    if (!parseJson(dump, root, error) || root.type != JsonValue::Type::Array) return false;
    const JsonValue* live = nullptr;
    const JsonValue* schema = nullptr;
    for (const auto& object : root.items) {
        const auto* type = object.get("type");
        const auto* props = object.get("props");
        const auto* name = props ? props->get("metadata.name") : nullptr;
        if (!type || type->text != "PipeWire:Interface:Metadata" || !name) continue;
        if (name->text == "sm-settings") {
            if (live) return false;
            live = &object;
        } else if (name->text == "schema-sm-settings") {
            if (schema) return false;
            schema = &object;
        }
    }
    SettingsEntries values, definitions;
    if (!live || !schema || !collectSettingsEntries(*live, values) || !collectSettingsEntries(*schema, definitions))
        return false;

    MicState snapshot;
    snapshot.loaded = true;
    for (const auto& [key, known, value] : {
             std::tuple{kEchoCancelKey, &snapshot.echoKnown, &snapshot.echo},
             std::tuple{kNoiseSuppressionKey, &snapshot.nsKnown, &snapshot.ns},
             std::tuple{kSteadyNoiseKey, &snapshot.steadyKnown, &snapshot.steady},
             std::tuple{kAutoGainKey, &snapshot.gainKnown, &snapshot.gain}}) {
        if (!definitions.count(key) && !values.count(key)) continue;
        if (!definitions.count(key) || !readSettingsBool(values, key, *value)) return false;
        *known = true;
    }
    int trial = 0;
    int deferred = 0;
    for (const auto& [key, known, value] : {
             std::tuple{kNoiseModeKey, &snapshot.hasNoiseSelector, &snapshot.noiseSelection},
             std::tuple{kNoiseTrialKey, &snapshot.hasNoiseTrial, &trial},
             std::tuple{kNoiseDeferredKey, &snapshot.hasNoiseDeferral, &deferred}}) {
        if (!definitions.count(key) && !values.count(key)) continue;
        const auto* definition = settingValue(definitions, key);
        if (!definition || !definition->isObject() || !readSettingsSelection(values, key, *value)) return false;
        const auto max = settingsInt(definition->get("max"));
        if (!max || *value > *max) return false;
        if (key == kNoiseModeKey) snapshot.noiseModeMax = max;
        if (key == kNoiseTrialKey) snapshot.noiseTrialMax = max;
        *known = true;
    }
    finishMicSettings(snapshot, deferred);
    state = std::move(snapshot);
    return true;
}

namespace {
bool readOwnEchoPresent();  // 下（parseNodePresent のあと）で定義

namespace fs = std::filesystem;

fs::path activeReleasePath() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') return {};
    const fs::path store = fs::path(home) / ".local/state/frame-mic-tuner/installations";
    std::error_code ec;
    if (fs::exists(store / "pending-activation.json", ec) || ec) return {};
    return store / "current";
}

bool markerMatchesBoot(std::ifstream& marker) {
    std::string markerBootId;
    if (!std::getline(marker, markerBootId) || markerBootId.empty()) return false;
    std::ifstream boot("/proc/sys/kernel/random/boot_id");
    std::string bootId;
    return std::getline(boot, bootId) && markerBootId == bootId;
}

bool firstInstallNeedsRestart() {
    const fs::path current = activeReleasePath();
    if (current.empty()) return false;
    std::ifstream marker(current / "first-install-boot");
    std::string fragment;
    std::error_code ec;
    return markerMatchesBoot(marker) && std::getline(marker, fragment, '\0') && !fragment.empty() &&
           fs::equivalent(fragment, current / "90-frame-mic.conf", ec);
}
}  // namespace

bool panelUpdateNeedsRestart() {
    const fs::path current = activeReleasePath();
    if (current.empty()) return false;
    std::ifstream marker(current / "panel-update-boot");
    return markerMatchesBoot(marker);
}

MicState readMicSettings() {
    MicState state;
    state.loaded = true;
    const std::vector<std::string> metadataArgv = {"pw-dump", "Metadata"};
    const std::vector<std::string> settingsArgv = {"wpctl", "settings"};
    constexpr int readTimeoutMs = 400;
    constexpr auto retryDelay = std::chrono::milliseconds(120);
    int attempts = 0;
    const auto started = std::chrono::steady_clock::now();
    std::string detail;
    const auto remember = [&detail](const std::string& issue) {
        if (!detail.empty()) detail += " | ";
        detail += issue;
    };
    const auto read = [&](const std::vector<std::string>& args) {
        ++attempts;
        CommandResult result = runCommand(args, readTimeoutMs);
        if (!result.ok()) remember(describeCommand(args, result));
        return result;
    };
    // WirePlumber publishes the live settings and their schema through PipeWire.
    // Read them together without loading wpctl's WirePlumber plugins on every poll.
    const auto readMetadata = [&] {
        const auto result = read(metadataArgv);
        if (!result.ok()) return false;
        if (!parseSettingsDump(result.out, state)) {
            remember("incomplete WirePlumber settings metadata");
            return false;
        }
        if (state.readError != MicError::None) remember("metadata keys missing");
        return true;
    };
    bool metadata = readMetadata();
    if (metadata && state.readError == MicError::NotInstalled && !state.echoKnown && !state.nsKnown &&
        !state.hasNoiseSelector && firstInstallNeedsRestart()) {
        state.readError = MicError::FirstInstallNeedsRestart;
    }
    if (!metadata || state.readError == MicError::NotInstalled) {
        std::this_thread::sleep_for(retryDelay);
        metadata = readMetadata();
    }
    if (!metadata) {
        // Compatibility for PipeWire builds that cannot dump settings metadata.
        const auto readWpctl = [&] {
            const auto result = read(settingsArgv);
            state = {};
            state.loaded = true;
            state.readError = MicError::ReadSettings;
            if (!result.ok() || result.out.find("Settings:") == std::string::npos) return;
            parseSettingsList(result.out, state);
            if (state.readError != MicError::None) remember("wpctl keys missing");
        };
        readWpctl();
        if (state.readError != MicError::None) {
            std::this_thread::sleep_for(retryDelay);
            readWpctl();
        }
    }
    const char* settingsStatus = state.readError == MicError::ReadSettings ? "read_failed" :
        state.readError == MicError::FirstInstallNeedsRestart ? "restart_required" :
        state.readError == MicError::NotInstalled ? "keys_missing" :
        state.hasNoiseSelector && state.gainKnown ? "ready" : "legacy_schema";
    static thread_local DiagnosticState settingsHealth;
    static thread_local DiagnosticState settingsSource;
    const bool changed = settingsHealth.changed(settingsStatus);
    const bool sourceChanged = settingsSource.changed(metadata ? "metadata" : "wpctl");
    if (changed || sourceChanged || (attempts > (metadata ? 1 : 3) && state.readError == MicError::None)) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        diagnosticLog(state.readError == MicError::None || state.readError == MicError::FirstInstallNeedsRestart
                          ? LOG_NOTICE : LOG_WARNING,
                      "event=mic.settings outcome=%s echo_key=%d noise_key=%d mode_key=%d gain_key=%d"
                      " source=%s attempts=%d duration_ms=%lld detail=%s",
                      settingsStatus, state.echoKnown, state.nsKnown, state.hasNoiseSelector, state.gainKnown,
                      metadata ? "metadata" : "wpctl", attempts, static_cast<long long>(elapsed), detail.c_str());
    }
    return state;
}

MicState readMicState(bool withAutostart) {
    MicState state = readMicSettings();
    const std::vector<std::string> linkArgv = {"pw-link", "-l"};
    const CommandResult links = runCommand(linkArgv);
    if (links.ok()) {
        parseLinks(links.out, state);
        if (state.readError == MicError::NotInstalled && !state.echoKnown && !state.nsKnown &&
            !state.hasNoiseSelector && firstInstallNeedsRestart()) {
            state.readError = MicError::FirstInstallNeedsRestart;
        }
    } else {
        if (state.readError == MicError::None) state.readError = MicError::ReadLinks;
    }
    static thread_local DiagnosticState linksHealth;
    if (linksHealth.changed(links.ok() ? "readable" : "command_failed")) {
        diagnosticLog(links.ok() ? LOG_NOTICE : LOG_WARNING, "event=mic.links outcome=%s detail=%s",
                      links.ok() ? "readable" : "command_failed", links.ok() ? "" : describeCommand(linkArgv, links).c_str());
    }

    // ミュート（Steam・wpctl・aux ボタンなど、どこから入っても気づけるよう、毎回読む）。読めなくても失敗の表示はしない
    state.muteKnown = readMute(state.muted);

    if (state.hasNoiseSelector) {
        const NoiseGraph graph = readNoiseGraph(state.noiseMode());
        state.nativeRnn = graph.nativeRnn;
        if ((checksNoiseRoute(state.noiseMode()) || (state.nativeRnn && state.noiseMode() == NoiseMode::Valve)) &&
            state.noiseRoute != NoiseRoute::Deferred) state.noiseRoute = graph.route;
        state.liveNoise = graph.liveCapable;
        state.liveNoiseProtected = graph.captureProtected;
        state.liveNoiseSwitching = graph.liveSwitching;
        state.voiceTapSource = graph.voiceTapSource;
        if (graph.nativeRnnPath) state.activeLiveNoise = NoiseMode::Valve;
        else if (graph.livePath && graph.liveNoise.active())
            state.activeLiveNoise = static_cast<NoiseMode>(graph.liveNoise.active());
        state.captureWarmRequired = !graph.readable || graph.warmRequired;
        state.captureWarmReady = graph.warmReady;
        if (graph.voiceStandby) {
            state.users.erase(std::remove(state.users.begin(), state.users.end(), "frame-mic-tuner-record"), state.users.end());
            state.inUse = state.linksKnown && !state.users.empty();
        }
    }
    state.nsParams = readNsParams(state.usesLiveNsControls());
    if (state.noiseMode() != NoiseMode::XiphRnn) {
        state.steadyParams = readSteadyParams(state.noiseMode(), state.liveNoise);
    }
    // 自動音量調整なしのエコー除去は、使いたいとき（自動音量オフ・エコー除去オン）だけ確かめる
    if (state.gainKnown && !state.gain && state.echoKnown && state.echo) {
        state.ownEchoKnown = state.linksKnown && state.inUse
            ? std::any_of(state.chain.begin(), state.chain.end(), [](const ChainStage& stage) {
                return stage.name == kOwnEchoStagePrefix;
            })
            : readOwnEchoPresent();
    }

    if (!withAutostart) return state;
    // is-enabled は「無効」「見つからない」でも 0 以外の終了コードを返すので、出力で見分ける
    const std::vector<std::string> enabledArgv = {"systemctl", "--user", "is-enabled", kServiceName};
    const CommandResult enabled = runCommand(enabledArgv);
    if (enabled.status == CommandResult::Status::Ok || enabled.status == CommandResult::Status::Failed) {
        state.autostart = parseAutostart(enabled.out);
    }
    if (state.autostart == Autostart::Unknown) {
        std::fprintf(stderr, "[自動起動] 状態を読めません: %s（出力: %s）\n", describeCommand(enabledArgv, enabled).c_str(),
                     trim(enabled.out).c_str());
    }
    return state;
}

bool sameMicState(const MicState& a, const MicState& b) {
    if (a.chain.size() != b.chain.size()) return false;
    for (size_t i = 0; i < a.chain.size(); ++i) {
        if (a.chain[i].kind != b.chain[i].kind || a.chain[i].name != b.chain[i].name) return false;
    }
    const NsParams& pa = a.nsParams;
    const NsParams& pb = b.nsParams;
    const bool sameNs = pa.nodeKnown == pb.nodeKnown && pa.nodeId == pb.nodeId && pa.vadKnown == pb.vadKnown &&
                        pa.vad == pb.vad && pa.graceKnown == pb.graceKnown && pa.grace == pb.grace;
    const SteadyParams& sa = a.steadyParams;
    const SteadyParams& sb = b.steadyParams;
    const bool sameSteady = a.steadyKnown == b.steadyKnown && a.steady == b.steady && a.steadyMissing == b.steadyMissing &&
                            a.steadyLeftOn == b.steadyLeftOn &&
                            sa.nodeKnown == sb.nodeKnown && sa.nodeId == sb.nodeId && sa.dbKnown == sb.dbKnown &&
                            sa.nodeSerial == sb.nodeSerial && sa.db == sb.db && a.steadyApplied == b.steadyApplied;
    const bool sameGain = a.gainKnown == b.gainKnown && a.gain == b.gain && a.gainMissing == b.gainMissing &&
                          a.ownEchoKnown == b.ownEchoKnown;
    return a.loaded == b.loaded && a.echoKnown == b.echoKnown && a.echo == b.echo && a.nsKnown == b.nsKnown &&
           a.ns == b.ns && a.hasNoiseSelector == b.hasNoiseSelector && a.hasNoiseTrial == b.hasNoiseTrial &&
           a.noiseSelection == b.noiseSelection && a.hasNoiseDeferral == b.hasNoiseDeferral &&
           a.noiseModeMax == b.noiseModeMax && a.noiseTrialMax == b.noiseTrialMax &&
           a.noiseRoute == b.noiseRoute && a.pendingNoiseOutput == b.pendingNoiseOutput &&
           a.captureWarmRequired == b.captureWarmRequired && a.captureWarmReady == b.captureWarmReady &&
           a.liveNoise == b.liveNoise && a.nativeRnn == b.nativeRnn && a.liveNoiseProtected == b.liveNoiseProtected &&
           a.liveNoiseSwitching == b.liveNoiseSwitching && a.activeLiveNoise == b.activeLiveNoise &&
           a.voiceTapSource == b.voiceTapSource &&
           a.linksKnown == b.linksKnown && a.inUse == b.inUse && a.muteKnown == b.muteKnown &&
           a.muted == b.muted && a.autostart == b.autostart && sameNs && a.nsApplied == b.nsApplied && sameSteady && sameGain &&
           a.devices == b.devices && a.readError == b.readError && a.writeError == b.writeError &&
           a.lastSkippedWrite == b.lastSkippedWrite && a.lastSkippedProfile == b.lastSkippedProfile;
}

double clampNsVad(double value) {
    return std::round(std::clamp(value, kNsVadMin, kNsVadMax));
}

double clampNsGrace(double value) {
    return std::round(std::clamp(value, kNsGraceMin, kNsGraceMax) / 10.0) * 10.0;
}

double clampSteadyDb(double value) {
    return std::round(std::clamp(value, kSteadyDbMin, kSteadyDbMax));
}

namespace {

/**
 * pw-dump の出力（JSON）から、名前の合うノードの id と、LADSPA の control の値（名前 → 値）を読む。
 * @param text 出力
 * @param nodeName ノード名（例: "ns_capture"）
 * @param nodeId 見つかったときの id の書き込み先
 * @param controls 見つかったときの control の書き込み先（info.params.Props の "params": [名前, 値, ...]）
 * @return ノードが見つかったら true
 */
bool parseFilterDump(const std::string& text, const char* nodeName, int& nodeId, std::map<std::string, double>& controls,
                     std::string* nodeSerial = nullptr) {
    JsonValue root;
    std::string error;
    if (!parseJson(text, root, error) || root.type != JsonValue::Type::Array) return false;
    for (const JsonValue& object : root.items) {
        const JsonValue* info = object.get("info");
        const JsonValue* props = info != nullptr ? info->get("props") : nullptr;
        const JsonValue* name = props != nullptr ? props->get("node.name") : nullptr;
        if (name == nullptr || !name->isString() || name->text != nodeName) continue;
        const JsonValue* id = object.get("id");
        if (id == nullptr || !id->isNumber()) continue;
        nodeId = static_cast<int>(id->number);
        if (nodeSerial != nullptr) {
            const JsonValue* serial = props->get("object.serial");
            if (serial != nullptr && (serial->isNumber() || serial->isString())) *nodeSerial = serial->text;
        }
        // info.params.Props は複数のオブジェクトの配列。LADSPA の control は "params": [名前, 値, 名前, 値, ...] にある
        const JsonValue* paramsObject = info->get("params");
        const JsonValue* propsList = paramsObject != nullptr ? paramsObject->get("Props") : nullptr;
        if (propsList == nullptr || propsList->type != JsonValue::Type::Array) return true;
        for (const JsonValue& entry : propsList->items) {
            const JsonValue* list = entry.get("params");
            if (list == nullptr || list->type != JsonValue::Type::Array) continue;
            for (size_t i = 0; i + 1 < list->items.size(); i += 2) {
                const JsonValue& key = list->items[i];
                const JsonValue& value = list->items[i + 1];
                if (key.isString() && value.isNumber()) controls[key.text] = value.number;
            }
        }
        return true;
    }
    return false;
}

}  // namespace

NsParams parseNsDump(const std::string& text) {
    NsParams params;
    std::map<std::string, double> controls;
    if (!parseFilterDump(text, kLiveNoiseCapture, params.nodeId, controls) &&
        !parseFilterDump(text, kNsNodeName, params.nodeId, controls)) return params;
    params.nodeKnown = true;
    const auto vad = controls.find(kNsVadParam);
    if (vad != controls.end()) {
        params.vadKnown = true;
        params.vad = vad->second;
    }
    const auto grace = controls.find(kNsGraceParam);
    if (grace != controls.end()) {
        params.graceKnown = true;
        params.grace = grace->second;
    }
    return params;
}

const char* noisePluginNode(NoiseMode mode) {
    if (mode == NoiseMode::FftV2) return kFftV2Capture;
    if (mode == NoiseMode::FftV3) return kFftV3Capture;
    if (mode == NoiseMode::XiphRnn) return kXiphRnnCapture;
    return kSteadyNodeName;
}

NoiseMode customNoiseStageMode(const std::string& stage) {
    if (stage == "frame_mic_fft_v2") return NoiseMode::FftV2;
    if (stage == "frame_mic_fft_v3") return NoiseMode::FftV3;
    if (stage == "frame_mic_xiphrnn") return NoiseMode::XiphRnn;
    return startsWith(stage, kSteadyStagePrefix) ? NoiseMode::FftLegacy : NoiseMode::Off;
}

SteadyParams parseSteadyDump(const std::string& text, NoiseMode mode) {
    SteadyParams params;
    std::map<std::string, double> controls;
    if (parseFilterDump(text, kLiveNoiseCapture, params.nodeId, controls, &params.nodeSerial)) {
        params.control = mode == NoiseMode::FftV2 ? "noise_suppressor_mono:FFT-v2 Strength (dB)"
            : mode == NoiseMode::FftV3 ? "noise_suppressor_mono:FFT-Experimental Strength (dB)"
            : "noise_suppressor_mono:Legacy Strength (dB)";
    } else if (!parseFilterDump(text, noisePluginNode(mode), params.nodeId, controls, &params.nodeSerial)) {
        return params;
    }
    params.nodeKnown = true;
    const auto db = controls.find(params.control);
    if (db != controls.end()) {
        params.dbKnown = true;
        params.db = db->second;
    }
    return params;
}

bool sameSteadyNode(const SteadyParams& a, const SteadyParams& b) {
    return a.nodeKnown && b.nodeKnown && a.nodeId == b.nodeId && a.nodeSerial == b.nodeSerial &&
           std::string_view(a.control) == b.control;
}

bool parseNodePresent(const std::string& text, const char* nodeName) {
    int nodeId = -1;
    std::map<std::string, double> controls;
    return parseFilterDump(text, nodeName, nodeId, controls);
}

namespace {

/**
 * Check whether all streams of the custom echo canceller are available while the mic is idle.
 */
bool readOwnEchoPresent() {
    const std::vector<std::string> argv = {"pw-dump"};
    const CommandResult result = runCommand(argv, 300, kPipeWireGraphOutputLimit);
    if (!result.ok()) {
        std::fprintf(stderr, "[エコー除去] 自動音量調整なしの方を読めません: %s\n", describeCommand(argv, result).c_str());
        return false;
    }
    JsonValue root;
    std::string error;
    if (!parseJson(result.out, root, error) || root.type != JsonValue::Type::Array) return false;
    std::set<std::string> available;
    for (const JsonValue& object : root.items) {
        const JsonValue* info = object.get("info");
        const JsonValue* props = info ? info->get("props") : nullptr;
        const JsonValue* name = props ? props->get("node.name") : nullptr;
        const JsonValue* state = info ? info->get("state") : nullptr;
        if (name && name->isString() && (!state || state->text != "error")) available.insert(name->text);
    }
    return available.count(kOwnEchoNodeName) && available.count("frame_mic_ec_sink") &&
           available.count("frame_mic_ec_capture") && available.count("frame_mic_ec_filter_chain_playback");
}

}  // namespace

SteadyParams readSteadyParams(NoiseMode mode, bool live) {
    const std::vector<std::string> argv = {"pw-dump", live ? kLiveNoiseCapture : noisePluginNode(mode)};
    const CommandResult result = runCommand(argv);
    if (!result.ok()) {
        std::fprintf(stderr, "[一定の雑音] 値を読めません: %s\n", describeCommand(argv, result).c_str());
        return SteadyParams();
    }
    // サービスが動いていないときは空の配列（[]）が返るだけなので、ログは出さない（毎秒読むため）
    return parseSteadyDump(result.out, mode);
}

bool writeSteadyParams(int nodeId, double db, const char* control) {
    if (nodeId < 0) return false;
    // 数値はアプリで範囲に丸めてから文字列にする（外から来た文字列は混ぜない）
    char pod[128];
    std::snprintf(pod, sizeof(pod), "{ params = [ \"%s\" %.1f ] }", control, clampSteadyDb(db));
    const std::vector<std::string> argv = {"pw-cli", "set-param", std::to_string(nodeId), "Props", pod};
    const CommandResult result = runCommand(argv);
    std::fprintf(stderr, "[一定の雑音] %s\n", describeCommand(argv, result).c_str());
    return result.ok();
}

namespace {

/**
 * 読んだ値が、その強さと同じか（1 dB 単位に丸めた値どうし）。
 */
bool sameSteadyValue(const SteadyParams& read, double db) {
    return read.dbKnown && std::fabs(read.db - db) < 0.5;
}

}  // namespace

SteadyHiddenWrite noteSteadyWrite(const SteadyParams& read, int nodeId, double db) {
    SteadyHiddenWrite hidden;
    if (!read.nodeKnown || read.nodeId != nodeId || !read.dbKnown) return hidden;
    if (sameSteadyValue(read, clampSteadyDb(db))) return hidden;
    hidden.nodeId = nodeId;
    hidden.staleDb = read.db;
    return hidden;
}

void showHiddenSteady(SteadyParams& read, SteadyHiddenWrite& hidden, double db) {
    if (hidden.nodeId < 0) return;
    if (!read.nodeKnown || read.nodeId != hidden.nodeId) {
        hidden = SteadyHiddenWrite();
        return;
    }
    if (sameSteadyValue(read, hidden.staleDb)) {
        read.db = clampSteadyDb(db);
    } else if (!sameSteadyValue(read, clampSteadyDb(db))) {
        hidden = SteadyHiddenWrite();
    }
}

bool needSteadyWrite(const SteadyParams& now, double db, bool onlyIfChanged, const SteadyHiddenWrite& hidden) {
    if (!onlyIfChanged) return true;
    if (hidden.nodeId >= 0 && hidden.nodeId == now.nodeId) return true;
    return !sameSteadyValue(now, clampSteadyDb(db));
}

NsParams readNsParams(bool live) {
    const std::vector<std::string> argv = {"pw-dump", live ? kLiveNoiseCapture : kNsNodeName};
    const CommandResult result = runCommand(argv);
    if (!result.ok()) {
        std::fprintf(stderr, "[ノイズ除去] 値を読めません: %s\n", describeCommand(argv, result).c_str());
        return NsParams();
    }
    return parseNsDump(result.out);
}

bool writeNsParams(int nodeId, double vad, double grace) {
    if (nodeId < 0) return false;
    // 数値はアプリで範囲に丸めてから文字列にする（外から来た文字列は混ぜない）
    char pod[256];
    std::snprintf(pod, sizeof(pod), "{ params = [ \"%s\" %.1f \"%s\" %.1f ] }", kNsVadParam, clampNsVad(vad),
                  kNsGraceParam, clampNsGrace(grace));
    const std::vector<std::string> argv = {"pw-cli", "set-param", std::to_string(nodeId), "Props", pod};
    const CommandResult result = runCommand(argv);
    std::fprintf(stderr, "[ノイズ除去] %s\n", describeCommand(argv, result).c_str());
    return result.ok();
}

namespace {

/**
 * 読んだ値が、その判定の厳しさと余韻と同じか（1% / 10ms 単位に丸めた値どうし）。
 */
bool sameNsValues(const NsParams& read, double vad, double grace) {
    return read.vadKnown && read.graceKnown && std::fabs(read.vad - vad) < 0.5 && std::fabs(read.grace - grace) < 0.5;
}

}  // namespace

NsHiddenWrite noteNsWrite(const NsParams& read, int nodeId, double vad, double grace) {
    NsHiddenWrite hidden;
    if (!read.nodeKnown || read.nodeId != nodeId || !read.vadKnown || !read.graceKnown) return hidden;
    if (sameNsValues(read, clampNsVad(vad), clampNsGrace(grace))) return hidden;
    hidden.nodeId = nodeId;
    hidden.staleVad = read.vad;
    hidden.staleGrace = read.grace;
    return hidden;
}

void showHiddenNs(NsParams& read, NsHiddenWrite& hidden, double vad, double grace) {
    if (hidden.nodeId < 0) return;
    if (!read.nodeKnown || read.nodeId != hidden.nodeId) {
        hidden = NsHiddenWrite();
        return;
    }
    if (sameNsValues(read, hidden.staleVad, hidden.staleGrace)) {
        read.vad = clampNsVad(vad);
        read.grace = clampNsGrace(grace);
    } else if (!sameNsValues(read, clampNsVad(vad), clampNsGrace(grace))) {
        hidden = NsHiddenWrite();
    }
}

bool needNsWrite(const NsParams& now, double vad, double grace, bool onlyIfChanged, const NsHiddenWrite& hidden) {
    if (!onlyIfChanged) return true;
    if (hidden.nodeId >= 0 && hidden.nodeId == now.nodeId) return true;
    return !sameNsValues(now, clampNsVad(vad), clampNsGrace(grace));
}

namespace {
// wpctl can exit successfully before its settings metadata is available.
// Retry only explicit rejections. A timeout may already have applied a write.
CommandResult runSetting(const std::vector<std::string>& argv, const std::function<bool()>& canRetry = {}) {
    for (int attempt = 1;; ++attempt) {
        auto result = runCommand(argv);
        if (!result.ok()) return result;
        const bool missing = startsWith(result.out, "Setting '") && result.out.find("' not found") != std::string::npos;
        if (!missing && !startsWith(result.out, "Failed to set setting '") &&
            !startsWith(result.out, "Failed to update and save setting '") &&
            !startsWith(result.out, "Failed to save setting '")) return result;
        diagnosticLog(LOG_WARNING, "event=setting.rejected attempt=%d detail=%s", attempt, result.out.c_str());
        result.status = CommandResult::Status::Failed;
        if (attempt >= 3) return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(40 * attempt));
        if (canRetry && !canRetry()) return result;
    }
}
}  // namespace

bool writeSetting(const char* key, bool value) {
    const char* expected = value ? "true" : "false";
    const std::vector<std::string> argv = {"wpctl", "settings", "--save", key, expected};
    const CommandResult result = runSetting(argv);
    if (!result.ok()) {
        diagnosticLog(LOG_WARNING, "event=setting.write key=%s requested=%s outcome=command_failed detail=%s",
                      key, expected, describeCommand(argv, result).c_str());
        return false;
    }
    // wpctl は知らないキーでも終了コード 0 のことがあるので、読み返して確かめる
    const std::vector<std::string> readArgv = {"wpctl", "settings", key};
    CommandResult readback = runSetting(readArgv);
    const auto liveMatches = [&] {
        bool now;
        return readback.ok() && parseSettingValue(readback.out, now) && now == value;
    };
    const std::string saved = std::string("Saved: ") + expected;
    if (!liveMatches()) {
        diagnosticLog(LOG_WARNING, "event=setting.write key=%s requested=%s outcome=live_readback_failed detail=%s",
                      key, expected, describeCommand(readArgv, readback).c_str());
        return false;
    }

    // Older wpctl versions can save the previous value during a combined set and save.
    bool confirmed = readback.out.find(saved) != std::string::npos;
    if (!confirmed) {
        runSetting({"wpctl", "settings", "--save", key}, [&] {
            readback = runSetting(readArgv);
            return liveMatches();
        });
        readback = runSetting(readArgv);
        confirmed = liveMatches() && readback.out.find(saved) != std::string::npos;
    }
    diagnosticLog(confirmed ? LOG_NOTICE : LOG_WARNING, "event=setting.write key=%s requested=%s outcome=%s",
                  key, expected, confirmed ? "verified" : "save_readback_failed");
    return confirmed;
}

namespace {
CommandResult setNoiseSelection(int selection, const std::function<bool()>& cancelled = {}) {
    return runSetting({"wpctl", "settings", kNoiseModeKey, std::to_string(selection)},
                      [&] { return !cancelled || !cancelled(); });
}

struct NoiseSelection {
    int current;
    std::optional<int> saved;
};

std::optional<NoiseSelection> readNoiseSelection(const char* key = kNoiseModeKey) {
    const CommandResult result = runSetting({"wpctl", "settings", key});
    int current = 0;
    if (!result.ok() || !parseNoiseSelection(result.out, current)) return std::nullopt;
    const size_t pos = result.out.find("Saved: ");
    if (pos == std::string::npos) return NoiseSelection{current, std::nullopt};
    const size_t start = pos + 7;
    if (start >= result.out.size() || result.out[start] < '0' || result.out[start] > kMaxNoiseSelection) return std::nullopt;
    if (start + 1 < result.out.size() && result.out[start + 1] != ')' && result.out[start + 1] != ']' &&
        !std::isspace(static_cast<unsigned char>(result.out[start + 1]))) return std::nullopt;
    return NoiseSelection{current, result.out[start] - '0'};
}

bool cancelNoiseSelection(int selection, const NoiseSelection& previous, const std::function<bool()>& cancelled) {
    if (!cancelled || !cancelled()) return false;
    if (previous.current == selection) return true;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto actual = readNoiseSelection();
        if (!actual) continue;
        // A completed save or a separate writer takes ownership of the value.
        if (actual->current != selection || actual->saved != previous.saved || actual->saved == selection) break;
        setNoiseSelection(previous.current);
    }
    return true;
}

CommandResult saveCurrentNoiseSelection(int selection, const std::function<bool()>& cancelled) {
    // --save persists the current value. Do not retry on behalf of a different writer.
    return runSetting({"wpctl", "settings", "--save", kNoiseModeKey}, [&] {
        const auto actual = readNoiseSelection();
        return actual && actual->current == selection && (!cancelled || !cancelled());
    });
}

bool saveNoiseSelection(int selection, const std::function<bool()>& cancelled) {
    // Older wpctl versions save the previous value if set and save are combined.
    const CommandResult save = saveCurrentNoiseSelection(selection, cancelled);
    const auto actual = readNoiseSelection();
    return save.ok() && actual && actual->current == selection && actual->saved == selection;
}

LiveNoiseState readLiveNoiseState() {
    const auto reply = runCommand({"pw-metadata", "-n", "filters", "0", kLiveNoiseState}, 300, 4096);
    if (!reply.ok()) return {};
    const std::string marker = std::string("key:'") + kLiveNoiseState + "' value:'";
    const auto match = reply.out.find(marker);
    if (match == std::string::npos) return {};
    const auto start = match + marker.size();
    return LiveNoiseState::parse(std::string_view(reply.out).substr(start, reply.out.find('\'', start) - start));
}

MicError writeLiveNoiseMode(NoiseMode mode, bool onlyIfChanged, const NoiseGraph& initial,
                           std::optional<NoiseMode>* savedFallback, const std::function<bool()>& cancelled) {
    const int selection = static_cast<int>(mode);
    const auto error = mode == NoiseMode::XiphRnn ? MicError::WriteXiphRnnUnavailable
        : isFft(mode) ? MicError::WriteFftUnavailable : MicError::WriteNs;
    const auto previous = readNoiseSelection();
    if (!previous) return MicError::WriteNs;
    const bool native = mode == NoiseMode::Valve && initial.nativeRnn;
    if (onlyIfChanged && previous->current == selection && previous->saved == selection &&
        ((native && initial.nativeRnnPath && (!initial.warmRequired || initial.warmReady)) ||
         (!initial.captureProtected && !initial.liveRequest.value) ||
         (!native && initial.livePath && initial.liveRequest.mode() == selection &&
          initial.liveNoise.applied(initial.liveRequest)) ||
         (!initial.warmRequired && initial.frameRecorders.empty()))) return MicError::None;
    using namespace std::chrono;
    const auto saveIfCurrent = [&] {
        const auto actual = readNoiseSelection();
        return (!cancelled || !cancelled()) && actual && actual->current == selection &&
            (actual->saved == selection || saveNoiseSelection(selection, cancelled));
    };
    if (cancelled && cancelled()) return MicError::None;
    const bool submitted = setNoiseSelection(selection, cancelled).ok();
    if (submitted) {
        if (!initial.warmRequired && initial.frameRecorders.empty()) {
            // An on-demand or external input has no live Frame audio to switch.
            if (saveIfCurrent()) return MicError::None;
        } else {
            const auto deadline = steady_clock::now() + seconds(4);
            do {
                if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
                const auto live = native ? LiveNoiseState{} : readLiveNoiseState();
                if (!live.value || live.active() == selection || live.failed() == selection) {
                    const auto graph = readNoiseGraph(mode);
                    // The shared filter is parked while the native DSP feeds the public loopback.
                    if (native && graph.nativeRnnPath && (!graph.warmRequired || graph.warmReady) &&
                        saveIfCurrent()) return MicError::None;
                    if (graph.readable && !graph.liveFilterAvailable &&
                        (graph.route == NoiseRoute::Active || graph.route == NoiseRoute::Prepared) &&
                        (!graph.warmRequired || graph.warmReady) && saveIfCurrent()) return MicError::None;
                    const bool sameRequest = graph.liveRequest.mode() == selection &&
                        graph.liveRequest.generation() == graph.liveNoise.generation() &&
                        (initial.nativeRnnPath || previous->current == selection ||
                         graph.liveRequest.value != initial.liveRequest.value);
                    const bool legacy = !initial.captureProtected && !graph.captureProtected &&
                        !graph.liveRequest.value && !initial.liveRequest.value;
                    if ((sameRequest || legacy) && graph.liveNoise.failed() == selection) break;
                    if (!native && (sameRequest || legacy) && graph.liveNoise.active() == selection && graph.livePath &&
                        (!initial.nativeRnnPath || !graph.warmRequired || graph.warmReady)) {
                        // The shared source is already on the selected DSP. A
                        // reconnecting recorder or a save error cannot undo it.
                        if (saveIfCurrent()) return MicError::None;
                        if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
                        return MicError::WriteNs;
                    }
                }
                std::this_thread::sleep_for(milliseconds(100));
            } while (steady_clock::now() < deadline);
            if (!initial.warmRequired) {
                const auto graph = readNoiseGraph(mode);
                if (graph.readable && graph.frameRecorders.empty() && saveIfCurrent()) return MicError::None;
            }
        }
    }

    if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
    // The live DSP retries a failed request on the same public source, keeping
    // the previous denoiser or working dry capture until it can take over.
    if (initial.captureProtected && submitted) return error;
    const auto actual = readNoiseSelection();
    const int restore = initial.captureProtected && initial.livePath && initial.liveNoise.active()
        ? initial.liveNoise.active() : previous->current;
    if (actual && actual->current == selection && restore != selection) {
        if (!initial.captureProtected || restore != static_cast<int>(NoiseMode::Off)) {
            setNoiseSelection(restore);
        } else {
            // After a failed enable from Off, remember the already working
            // denoiser if it has taken over. Report the failed selection.
            const auto running = readNoiseGraph(mode);
            const int backup = running.liveNoise.active();
            const bool confirmed = running.liveRequest.mode() == selection &&
                running.liveRequest.value != initial.liveRequest.value &&
                running.liveRequest.generation() == running.liveNoise.generation();
            const bool captureReady = running.warmReady ||
                (!running.warmRequired && running.livePath && !running.frameRecorders.empty());
            if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
            if (confirmed && captureReady && running.liveNoise.failed() == selection &&
                backup > static_cast<int>(NoiseMode::Off) && setNoiseSelection(backup, cancelled).ok()) {
                if (saveNoiseSelection(backup, cancelled) && savedFallback) *savedFallback = static_cast<NoiseMode>(backup);
            }
        }
    }
    return error;
}

NoiseRoute waitForNoiseRoute(NoiseMode mode, const NoiseGraph& before, bool requirePrepared,
                             const std::function<bool()>& cancelled) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(requirePrepared ? 3500 : 750);
    NoiseRoute route;
    do {
        if (cancelled && cancelled()) return NoiseRoute::Unknown;
        const NoiseGraph now = readNoiseGraph(mode);
        route = now.route;
        if (route == NoiseRoute::Unavailable || route == NoiseRoute::Deferred) return route;
        if ((route == NoiseRoute::Active || route == NoiseRoute::Prepared) &&
            (!requirePrepared || !now.warmRequired || now.warmReady)) return route;
        if (route == NoiseRoute::Idle && !requirePrepared) {
            // A route can look idle while the previous Frame recorders are
            // still alive and waiting for their links to return.
            if (std::none_of(before.frameRecorders.begin(), before.frameRecorders.end(), [&](const std::string& id) {
                    return now.recorders.count(id);
                })) return route;
        }
        std::this_thread::sleep_for(milliseconds(40));
    } while (steady_clock::now() < deadline);
    return route == NoiseRoute::Unavailable || route == NoiseRoute::Unknown ? route : NoiseRoute::Unfiltered;
}

MicError writeVerifiedNoiseMode(NoiseMode mode, bool onlyIfChanged, bool withTrial, const NoiseGraph& before,
                               const std::function<bool()>& cancelled) {
    const bool xiph = mode == NoiseMode::XiphRnn;
    const auto unavailable = xiph ? MicError::WriteXiphRnnUnavailable
        : isFft(mode) ? MicError::WriteFftUnavailable : MicError::WriteNs;
    const int selection = static_cast<int>(mode);
    if (before.route == NoiseRoute::Unavailable || before.route == NoiseRoute::Unknown) {
        return unavailable;
    }
    const auto previous = readNoiseSelection();
    if (!previous) return MicError::WriteNs;
    // A background profile refresh must not restart a capture using the tracker's fallback.
    if (onlyIfChanged && previous->current == selection && previous->saved == selection) return MicError::None;
    const bool verifyPreparation = before.warmRequired || (before.preparesCapture && !before.frameRecorders.empty());

    const auto verifyRoute = [&](bool requirePrepared) {
        const NoiseRoute route = waitForNoiseRoute(mode, before, requirePrepared, cancelled);
        if (route == NoiseRoute::Active || route == NoiseRoute::Idle || route == NoiseRoute::Prepared ||
            route == NoiseRoute::Deferred) return MicError::None;
        if (route == NoiseRoute::Unavailable || route == NoiseRoute::Unknown) return unavailable;
        return xiph ? MicError::WriteXiphRnn : isFft(mode) ? MicError::WriteSteady : MicError::WriteNs;
    };
    if (cancelled && cancelled()) return MicError::None;
    const CommandResult set = withTrial ? runSetting({"wpctl", "settings", kNoiseTrialKey, std::to_string(selection)})
                                       : setNoiseSelection(selection, cancelled);
    MicError routeError = set.ok() ? verifyRoute(!withTrial && verifyPreparation) : MicError::WriteNs;
    auto actual = readNoiseSelection();
    if (!actual) actual = readNoiseSelection();
    bool attemptedCommit = !withTrial;
    if (withTrial) {
        const auto trial = readNoiseSelection(kNoiseTrialKey);
        const bool ownsTrial = trial && trial->current == selection;
        if (routeError == MicError::None && (!cancelled || !cancelled())) {
            if (!ownsTrial || !actual || actual->current != previous->current || actual->saved != previous->saved) {
                routeError = MicError::WriteNs;
            } else {
                attemptedCommit = true;
                setNoiseSelection(selection, cancelled);
                actual = readNoiseSelection();
                if (!actual) actual = readNoiseSelection();
            }
        }
        if (ownsTrial) runSetting({"wpctl", "settings", kNoiseTrialKey, "0"});
        if (!attemptedCommit) return routeError;
        if (routeError == MicError::None && verifyPreparation && actual && actual->current == selection) {
            routeError = verifyRoute(true);
        }
    }
    if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
    if (routeError == MicError::None && actual && actual->current == selection) {
        if (actual->saved == selection) return MicError::None;
        // Check both values even if wpctl timed out after sending the save.
        saveCurrentNoiseSelection(selection, cancelled);
        actual = readNoiseSelection();
        if (!actual) actual = readNoiseSelection();
        if (actual && actual->current == selection && actual->saved == selection) return MicError::None;
    }

    if (cancelNoiseSelection(selection, *previous, cancelled)) return MicError::None;
    // Restore the live value after a failed switch or save, provided it is still ours.
    if (previous->current != selection && actual && actual->current == selection) {
        setNoiseSelection(previous->current);
        actual = readNoiseSelection();
        if (actual && actual->current == previous->current) {
            const auto restoredMode = static_cast<NoiseMode>(previous->current);
            if (verifyPreparation && checksNoiseRoute(restoredMode)) waitForNoiseRoute(restoredMode, before, true, cancelled);
            return routeError == MicError::None ? MicError::WriteNs : routeError;
        }
    }
    if (!actual || (actual->current == selection && previous->current != selection)) {
        diagnosticLog(LOG_WARNING, "event=filter.rollback_unconfirmed requested=%s previous_mode=%d live_mode=%d",
                      noiseModeName(mode), previous->current, actual ? actual->current : -1);
    }
    return routeError == MicError::None ? MicError::WriteNs : routeError;
}
}  // namespace

MicError writeNoiseMode(NoiseMode mode, const MicState& before, bool skip, std::optional<double> strengthDb,
                        std::optional<NoiseMode>* savedFallback, const std::function<bool()>& cancelled) {
    if (cancelled && cancelled()) return MicError::None;
    if (savedFallback) savedFallback->reset();
    if (checksNoiseRoute(mode)) {
        const NoiseSchema schema = before.noiseSchemaFor(mode);
        if (schema == NoiseSchema::Outdated) return MicError::WriteNoiseNeedsRestart;
        if (schema == NoiseSchema::Unknown) return MicError::WriteNoiseSchemaUnavailable;
    }
    if (before.hasNoiseSelector) {
        const bool changing = before.noiseMode() != mode;
        const bool v3Switch = changing && (before.noiseMode() == NoiseMode::FftV3 || mode == NoiseMode::FftV3);
        if (v3Switch && !before.liveNoise && !before.hasNoiseDeferral) return MicError::WriteNoiseNeedsRestart;
        const bool verifyRoute = before.liveNoise || checksNoiseRoute(mode);
        const NoiseGraph graph = verifyRoute ? readNoiseGraph(mode) : NoiseGraph{};
        const bool useLive = before.liveNoise && (graph.liveFilterAvailable || !graph.readable);
        if (changing && isFft(mode) && strengthDb) {
            const SteadyParams target = readSteadyParams(mode, useLive);
            if (!target.nodeKnown && !useLive) return MicError::WriteFftUnavailable;
            if (target.nodeKnown && needSteadyWrite(target, *strengthDb, true, {})) {
                if (!writeSteadyParams(target.nodeId, *strengthDb, target.control)) return MicError::WriteSteadyDb;
                if (!sameSteadyNode(target, readSteadyParams(mode, useLive))) return MicError::WriteFftUnavailable;
            }
        }
        if (useLive) return writeLiveNoiseMode(mode, skip, graph, savedFallback, cancelled);
        if (verifyRoute)
            return writeVerifiedNoiseMode(mode, skip, before.hasNoiseTrial && !graph.captureProtected, graph, cancelled);
        const int selection = static_cast<int>(mode);
        if (skip && before.noiseMode() == mode) return MicError::None;
        const CommandResult result = setNoiseSelection(selection, cancelled);
        if (result.ok() && saveNoiseSelection(selection, cancelled)) return MicError::None;
        std::fprintf(stderr, "[Noise filter] %s (expected mode %d)\n",
                     describeCommand({"wpctl", "settings", kNoiseModeKey, std::to_string(selection)}, result).c_str(), selection);
        return MicError::WriteNs;
    }

    // During an upgrade the old tracker can keep handling its three modes until
    // WirePlumber reloads. Turn the old filter off before enabling another one.
    if (mode == NoiseMode::XiphRnn) return MicError::WriteXiphRnnUnavailable;
    if (checksNoiseRoute(mode)) return MicError::WriteFftUnavailable;
    const bool ns = mode == NoiseMode::Valve;
    const bool steady = mode == NoiseMode::FftLegacy;
    const bool writeNs = !skip || !before.nsKnown || before.ns != ns;
    const bool writeSteady = (!before.steadyMissing && (!skip || !before.steadyKnown || before.steady != steady)) ||
                             (before.steadyLeftOn && !steady);
    if (!steady && writeSteady && !writeSetting(kSteadyNoiseKey, false)) return MicError::WriteSteady;
    if (writeNs && !writeSetting(kNoiseSuppressionKey, ns)) return MicError::WriteNs;
    if (steady && before.steadyMissing) return MicError::WriteSteady;
    if (steady && writeSteady && !writeSetting(kSteadyNoiseKey, true)) return MicError::WriteSteady;
    return MicError::None;
}

bool writeMute(bool muted) {
    const std::string helper = audioPreferencesHelper();
    const char* value = muted ? "1" : "0";
    const std::vector<std::string> argv = helper.empty()
        ? std::vector<std::string>{"wpctl", "set-mute", kDefaultSource, value}
        : std::vector<std::string>{helper, "--set-mute", value};
    const CommandResult result = runCommand(argv, 21000);
    std::fprintf(stderr, "[マイク] %s\n", describeCommand(argv, result).c_str());
    if (!result.ok()) return false;
    // 書いたあとに読み返して、そうなったことを確かめる
    bool now = !muted;
    if (!readMute(now) || now != muted) {
        std::fprintf(stderr, "[マイク] %sことを確かめられません\n", muted ? "ミュートした" : "ミュートが外れた");
        return false;
    }
    return true;
}

bool writeAutostart(bool enable) {
    const std::vector<std::string> argv = {"systemctl", "--user", enable ? "enable" : "disable", kServiceName};
    const CommandResult result = runCommand(argv, 5000);
    std::fprintf(stderr, "[自動起動] %s\n", describeCommand(argv, result).c_str());
    return result.ok();
}

std::string describeChain(const MicState& state) {
    if (!state.linksKnown) return "（つながりを読めません）";
    std::string text = "マイク";
    for (const auto& stage : state.chain) {
        switch (stage.kind) {
            case ChainStage::Kind::Eq: text += " → EQ"; break;
            case ChainStage::Kind::EchoCancel: text += " → エコー除去"; break;
            case ChainStage::Kind::NoiseSuppression: text += " → ノイズ除去"; break;
            case ChainStage::Kind::SteadyNoise:
                text += " → ";
                if (stage.name == "frame_mic_live_noise") {
                    text += state.activeLiveNoise ? noiseModeName(*state.activeLiveNoise) : "unknown";
                } else {
                    text += noiseModeName(customNoiseStageMode(stage.name));
                }
                break;
            case ChainStage::Kind::Other: text += " → " + stage.name; break;
        }
    }
    return text + " → 出力";
}
