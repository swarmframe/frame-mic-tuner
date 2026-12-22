// マイクの状態の読み書きの実装。
#include "mic_state.h"

#include "command.h"
#include "json.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>

namespace {

/** Frame のマイク（ALSA のデジタルマイク）のノード。音の通り道の出発点。 */
constexpr const char* kMicSource = "alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kBuiltinLoopbackStream = "alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kBuiltinLoopbackDevice = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr const char* kXiphRnnCapture = "frame_mic_xiphrnn_capture";
constexpr const char* kXiphRnnSource = "frame_mic_xiphrnn_source";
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
    } else if ((startsWith(prefix, kSteadyStagePrefix) || prefix == "frame_mic_fft_v2" || prefix == "frame_mic_xiphrnn")) {
        stage.kind = ChainStage::Kind::SteadyNoise;
    } else if (startsWith(prefix, "echo_cancel") || startsWith(prefix, kOwnEchoStagePrefix)) {
        // Valve のエコー除去と、自動音量調整なしの方（どちらか 1 つだけが入る）
        stage.kind = ChainStage::Kind::EchoCancel;
    } else if (startsWith(prefix, "ns") || startsWith(prefix, "dsp")) {
        stage.kind = ChainStage::Kind::NoiseSuppression;
    }
    return stage;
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
 * 設定を 1 つ読む。
 * @param key 設定のキー
 * @param value 読めたときの書き込み先
 * @param error 失敗したときの種類の書き込み先（成功なら変えない）
 * @return 読めたら true
 */
bool readSetting(const char* key, bool& value, MicError& error) {
    const std::vector<std::string> argv = {"wpctl", "settings", key};
    const CommandResult result = runCommand(argv);
    if (result.ok() && parseSettingValue(result.out, value)) return true;
    // 設定が見つからない = WirePlumber に frame-mic-tracker と 90-frame-mic.conf が入っていない
    const bool notFound = result.ok() && result.out.find("not found") != std::string::npos;
    std::fprintf(stderr, "[マイク] 設定を読めません: %s%s\n", describeCommand(argv, result).c_str(),
                 notFound ? "（設定が見つかりません）" : "");
    error = notFound ? MicError::NotInstalled : MicError::ReadSettings;
    return false;
}

/**
 * 既定のマイクのミュートを読む（wpctl get-volume @DEFAULT_AUDIO_SOURCE@）。
 * @param muted 読めたときの書き込み先
 * @return 読めたら true
 */
bool readMute(bool& muted) {
    const std::vector<std::string> argv = {"wpctl", "get-volume", kDefaultSource};
    const CommandResult result = runCommand(argv);
    if (result.ok() && parseMute(result.out, muted)) return true;
    std::fprintf(stderr, "[マイク] ミュートを読めません: %s（出力: %s）\n", describeCommand(argv, result).c_str(),
                 trim(result.out).c_str());
    return false;
}

}  // namespace

bool parseSettingValue(const std::string& text, bool& value) {
    // "Value: true (Saved: true)" の形。一覧表示（wpctl settings）の "Value: true\t[Saved: true]" でも読める
    const size_t pos = text.find("Value: ");
    if (pos == std::string::npos) return false;
    const std::string rest = text.substr(pos + 7);
    if (startsWith(rest, "true")) {
        value = true;
        return true;
    }
    if (startsWith(rest, "false")) {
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
        const size_t end = text.find(std::string("\n") + prefix, begin + marker.size());
        return text.substr(begin, end == std::string::npos ? end : end - begin);
    }
    return {};
}

bool parseNoiseSelection(const std::string& text, int& selection) {
    const size_t pos = text.find("Value: ");
    if (pos == std::string::npos || pos + 7 >= text.size()) return false;
    const size_t start = pos + 7;
    const char value = text[start];
    if (value < '0' || value > '5' ||
        (start + 1 < text.size() && !std::isspace(static_cast<unsigned char>(text[start + 1])))) return false;
    selection = value - '0';
    return true;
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

    // 音を取っているノード（録音しているアプリ）: 既定のマイク（内蔵・外付けとも alsa_loopback_device...）から
    // 取っているものと、マイクのノードから直接取っているもの（フィルターと出力以外）
    for (const auto& edge : edges) {
        const bool fromDevice = startsWith(edge.first, kLoopbackDevicePrefix);
        const bool fromMic = edge.first == kMicSource;
        if (!fromDevice && !fromMic) continue;
        for (const auto& to : edge.second) {
            if (fromMic && (endsWith(to, "_capture") || startsWith(to, kLoopbackStreamPrefix))) continue;
            state.users.push_back(to);
        }
    }
    // マイクを使うアプリがいる間だけ、tracker がフィルター（内蔵マイクなら少なくとも EQ）を入れる。
    // 既定のマイクが外付けのときはフィルターが入らないので、録っているアプリがいるかで見る
    state.inUse = state.linksKnown && (!state.chain.empty() || !state.users.empty());
}

namespace {
struct XiphRnnGraph {
    XiphRnnRoute route = XiphRnnRoute::Unknown;
    std::set<std::string> recorders;
    std::set<std::string> frameRecorders;
};

std::string captureForSource(const std::string& name) {
    if (name == kBuiltinLoopbackDevice) return kBuiltinLoopbackStream;
    if (!endsWith(name, "_source")) return {};
    const std::string stage = name.substr(0, name.size() - 7);
    return stageOf(stage).kind == ChainStage::Kind::Other ? "" : stage + "_capture";
}

bool frameRouteSource(const std::string& name) {
    return name == kMicSource || !captureForSource(name).empty();
}

XiphRnnGraph parseXiphRnnGraph(const std::string& dump) {
    XiphRnnGraph graph;
    JsonValue root;
    std::string error;
    if (!parseJson(dump, root, error) || root.type != JsonValue::Type::Array) return graph;

    struct Node {
        std::string name;
        std::string group;
        std::string identity;
        std::string target;
        bool recorder;
        bool running;
        bool available;
    };
    struct Link {
        const Node* source;
        bool active;
    };
    std::map<std::string, Node> nodes;
    std::multimap<std::string, std::string> idsByName;
    bool hasCapture = false;
    bool hasSource = false;
    for (const JsonValue& object : root.items) {
        const JsonValue* id = object.get("id");
        const JsonValue* type = object.get("type");
        const JsonValue* info = object.get("info");
        if (!id || !id->isNumber() || !type || type->text != "PipeWire:Interface:Node" || !info) continue;
        const JsonValue* props = info->get("props");
        const JsonValue* name = props ? props->get("node.name") : nullptr;
        if (!name || !name->isString()) continue;
        const JsonValue* mediaClass = props->get("media.class");
        const JsonValue* virtualNode = props->get("node.virtual");
        const JsonValue* group = props->get("node.link-group");
        const JsonValue* serial = props->get("object.serial");
        const JsonValue* target = props->get("target.object");
        const JsonValue* state = info->get("state");
        const bool recorder = mediaClass && mediaClass->text == "Stream/Input/Audio" &&
                              !(virtualNode && (virtualNode->boolean || virtualNode->text == "true"));
        const std::string identity = serial ? "serial:" + serial->text : id->text;
        const bool available = !state || state->text != "error";
        nodes.emplace(id->text, Node{name->text, group ? group->text : "", identity, target ? target->text : "", recorder,
                                    state && state->text == "running", available});
        idsByName.emplace(name->text, id->text);
        if (recorder) graph.recorders.insert(identity);
        if (available) {
            hasCapture |= name->text == kXiphRnnCapture;
            hasSource |= name->text == kXiphRnnSource;
        }
    }
    if (!hasCapture || !hasSource) {
        graph.route = XiphRnnRoute::Unavailable;
        return graph;
    }

    std::map<std::string, std::vector<Link>> inputs;
    for (const JsonValue& object : root.items) {
        const JsonValue* type = object.get("type");
        const JsonValue* info = object.get("info");
        if (!type || type->text != "PipeWire:Interface:Link" || !info) continue;
        const JsonValue* state = info->get("state");
        const JsonValue* input = info->get("input-node-id");
        const JsonValue* output = info->get("output-node-id");
        if (!state || !input || !output) continue;
        const auto from = nodes.find(output->text);
        inputs[input->text].push_back({from == nodes.end() ? nullptr : &from->second, state->text == "active"});
    }

    // PipeWire links end at stream boundaries. Follow each filter's matching capture stream upstream.
    const auto fromFrameThroughXiph = [&](const auto& trace, const Node& source, bool throughXiph, int depth) -> bool {
        if (!source.available) return false;
        if (source.name == kMicSource) return throughXiph;
        if (depth == 0) return false;
        const auto [begin, end] = idsByName.equal_range(captureForSource(source.name));
        const std::vector<Link>* upstream = nullptr;
        for (auto it = begin; it != end; ++it) {
            const Node& capture = nodes.at(it->second);
            if (!capture.available || capture.group != source.group) continue;
            if (upstream != nullptr) return false;
            const auto found = inputs.find(it->second);
            if (found != inputs.end()) upstream = &found->second;
        }
        if (!upstream) return false;
        throughXiph |= source.name == kXiphRnnSource;
        bool active = false;
        for (const Link& link : *upstream) {
            if (!link.active) continue;
            if (!link.source || !trace(trace, *link.source, throughXiph, depth - 1)) return false;
            active = true;
        }
        return active;
    };

    graph.route = XiphRnnRoute::Idle;
    for (const auto& [id, recorder] : nodes) {
        if (!recorder.recorder) continue;
        const auto found = inputs.find(id);
        if (found == inputs.end()) {
            // A running stream can briefly have no links while WirePlumber reconnects it.
            if (frameRouteSource(recorder.target) || (recorder.target.empty() && recorder.running)) {
                graph.frameRecorders.insert(recorder.identity);
                graph.route = XiphRnnRoute::Unfiltered;
            }
            continue;
        }
        const auto& links = found->second;
        const bool recordsFrame = std::any_of(links.begin(), links.end(), [](const Link& link) {
            return link.source && frameRouteSource(link.source->name);
        });
        if (!recordsFrame) continue;
        graph.frameRecorders.insert(recorder.identity);
        bool active = false;
        bool verified = true;
        for (const Link& link : links) {
            if (!link.active) continue;
            if (!link.source || !fromFrameThroughXiph(fromFrameThroughXiph, *link.source, false, kMaxStages)) {
                verified = false;
                break;
            }
            active = true;
        }
        if (!active || !verified) graph.route = XiphRnnRoute::Unfiltered;
        else if (graph.route == XiphRnnRoute::Idle) graph.route = XiphRnnRoute::Active;
    }
    return graph;
}

XiphRnnGraph readXiphRnnGraph() {
    const CommandResult graph = runCommand({"pw-dump"}, 300);
    return graph.ok() ? parseXiphRnnGraph(graph.out) : XiphRnnGraph{};
}
}  // namespace

XiphRnnRoute parseXiphRnnRoute(const std::string& dump) { return parseXiphRnnGraph(dump).route; }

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

void parseSettingsList(const std::string& text, MicState& state) {
    state.noiseSelection = 0;
    state.hasNoiseSelector = parseNoiseSelection(settingEntry(text, kNoiseModeKey), state.noiseSelection);
    state.echoKnown = parseSettingFromList(text, kEchoCancelKey, state.echo);
    state.nsKnown = parseSettingFromList(text, kNoiseSuppressionKey, state.ns);
    state.steadyKnown = parseSettingFromList(text, kSteadyNoiseKey, state.steady);
    if (!state.steadyKnown) state.steady = false;
    state.gainKnown = parseSettingFromList(text, kAutoGainKey, state.gain);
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
    if (!state.echoKnown || !state.nsKnown) {
        // 一覧に無い = WirePlumber に frame-mic-tracker と 90-frame-mic.conf が入っていない
        std::fprintf(stderr, "[マイク] 設定 %s / %s が一覧にありません\n", kEchoCancelKey, kNoiseSuppressionKey);
        state.readError = MicError::NotInstalled;
    }
}

namespace {
bool readOwnEchoPresent();  // 下（parseNodePresent のあと）で定義
}  // namespace

MicState readMicState(bool withAutostart) {
    MicState state;
    state.loaded = true;
    // 3 つの設定は、一覧表示 1 回でまとめて読む（wpctl の起動 1 回ぶん、キーごとに呼ぶのと同じ重さ）
    const std::vector<std::string> settingsArgv = {"wpctl", "settings"};
    const CommandResult settings = runCommand(settingsArgv);
    if (settings.ok()) {
        parseSettingsList(settings.out, state);
    } else {
        std::fprintf(stderr, "[マイク] 設定を読めません: %s\n", describeCommand(settingsArgv, settings).c_str());
        state.readError = MicError::ReadSettings;
    }

    const std::vector<std::string> linkArgv = {"pw-link", "-l"};
    const CommandResult links = runCommand(linkArgv);
    if (links.ok()) {
        parseLinks(links.out, state);
    } else {
        std::fprintf(stderr, "[マイク] つながりを読めません: %s\n", describeCommand(linkArgv, links).c_str());
        if (state.readError == MicError::None) state.readError = MicError::ReadLinks;
    }

    // ミュート（Steam・wpctl・aux ボタンなど、どこから入っても気づけるよう、毎回読む）。読めなくても失敗の表示はしない
    state.muteKnown = readMute(state.muted);

    state.nsParams = readNsParams();
    if (state.noiseMode() == NoiseMode::XiphRnn) {
        state.xiphRnnRoute = readXiphRnnGraph().route;
    } else {
        state.steadyParams = readSteadyParams(state.noiseMode());
    }
    // 自動音量調整なしのエコー除去は、使いたいとき（自動音量オフ・エコー除去オン）だけ確かめる
    if (state.gainKnown && !state.gain && state.echoKnown && state.echo) state.ownEchoKnown = readOwnEchoPresent();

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
           a.ns == b.ns && a.hasNoiseSelector == b.hasNoiseSelector && a.noiseSelection == b.noiseSelection &&
           a.xiphRnnRoute == b.xiphRnnRoute && a.xiphRnnPendingOutput == b.xiphRnnPendingOutput &&
           a.linksKnown == b.linksKnown && a.inUse == b.inUse && a.muteKnown == b.muteKnown &&
           a.muted == b.muted && a.autostart == b.autostart && sameNs && a.nsApplied == b.nsApplied && sameSteady && sameGain &&
           a.devices == b.devices && a.readError == b.readError && a.writeError == b.writeError &&
           a.lastSkippedWrite == b.lastSkippedWrite;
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
    if (!parseFilterDump(text, kNsNodeName, params.nodeId, controls)) return params;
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
    if (mode == NoiseMode::FftV2) return "frame_mic_fft_v2_capture";
    if (mode == NoiseMode::XiphRnn) return kXiphRnnCapture;
    return kSteadyNodeName;
}

SteadyParams parseSteadyDump(const std::string& text, NoiseMode mode) {
    SteadyParams params;
    std::map<std::string, double> controls;
    if (!parseFilterDump(text, noisePluginNode(mode), params.nodeId, controls, &params.nodeSerial)) return params;
    params.nodeKnown = true;
    const auto db = controls.find(kSteadyDbParam);
    if (db != controls.end()) {
        params.dbKnown = true;
        params.db = db->second;
    }
    return params;
}

bool sameSteadyNode(const SteadyParams& a, const SteadyParams& b) {
    return a.nodeKnown && b.nodeKnown && a.nodeId == b.nodeId && a.nodeSerial == b.nodeSerial;
}

bool parseNodePresent(const std::string& text, const char* nodeName) {
    int nodeId = -1;
    std::map<std::string, double> controls;
    return parseFilterDump(text, nodeName, nodeId, controls);
}

namespace {

/**
 * 自動音量調整なしのエコー除去のノードがあるかを読む（pw-dump frame_mic_ec_source）。
 * @return あれば true（読めないときも false。そのとき tracker も Valve の方を使っているとみなす）
 */
bool readOwnEchoPresent() {
    const std::vector<std::string> argv = {"pw-dump", kOwnEchoNodeName};
    const CommandResult result = runCommand(argv);
    if (!result.ok()) {
        std::fprintf(stderr, "[エコー除去] 自動音量調整なしの方を読めません: %s\n", describeCommand(argv, result).c_str());
        return false;
    }
    return parseNodePresent(result.out, kOwnEchoNodeName);
}

}  // namespace

SteadyParams readSteadyParams(NoiseMode mode) {
    const std::vector<std::string> argv = {"pw-dump", noisePluginNode(mode)};
    const CommandResult result = runCommand(argv);
    if (!result.ok()) {
        std::fprintf(stderr, "[一定の雑音] 値を読めません: %s\n", describeCommand(argv, result).c_str());
        return SteadyParams();
    }
    // サービスが動いていないときは空の配列（[]）が返るだけなので、ログは出さない（毎秒読むため）
    return parseSteadyDump(result.out, mode);
}

bool writeSteadyParams(int nodeId, double db) {
    if (nodeId < 0) return false;
    // 数値はアプリで範囲に丸めてから文字列にする（外から来た文字列は混ぜない）
    char pod[128];
    std::snprintf(pod, sizeof(pod), "{ params = [ \"%s\" %.1f ] }", kSteadyDbParam, clampSteadyDb(db));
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

NsParams readNsParams() {
    const std::vector<std::string> argv = {"pw-dump", kNsNodeName};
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

bool writeSetting(const char* key, bool value) {
    const std::vector<std::string> argv = {"wpctl", "settings", "--save", key, value ? "true" : "false"};
    const CommandResult result = runCommand(argv);
    std::fprintf(stderr, "[マイク] %s\n", describeCommand(argv, result).c_str());
    if (!result.ok()) return false;
    // wpctl は知らないキーでも終了コード 0 のことがあるので、読み返して確かめる
    bool now = !value;
    MicError error = MicError::None;
    if (!readSetting(key, now, error) || now != value) {
        std::fprintf(stderr, "[マイク] 書いた値を読み返せません（%s）\n", key);
        return false;
    }
    return true;
}

namespace {
CommandResult setNoiseSelection(int selection) {
    return runCommand({"wpctl", "settings", kNoiseModeKey, std::to_string(selection)});
}

struct NoiseSelection {
    int current;
    std::optional<int> saved;
};

std::optional<NoiseSelection> readNoiseSelection() {
    const CommandResult result = runCommand({"wpctl", "settings", kNoiseModeKey});
    int current = 0;
    if (!result.ok() || !parseNoiseSelection(result.out, current)) return std::nullopt;
    const size_t pos = result.out.find("Saved: ");
    if (pos == std::string::npos) return NoiseSelection{current, std::nullopt};
    const size_t start = pos + 7;
    if (start >= result.out.size() || result.out[start] < '0' || result.out[start] > '5') return std::nullopt;
    if (start + 1 < result.out.size() && result.out[start + 1] != ')' && result.out[start + 1] != ']' &&
        !std::isspace(static_cast<unsigned char>(result.out[start + 1]))) return std::nullopt;
    return NoiseSelection{current, result.out[start] - '0'};
}

bool saveNoiseSelection(int selection) {
    // Older wpctl versions save the previous value if set and save are combined.
    const CommandResult save = runCommand({"wpctl", "settings", "--save", kNoiseModeKey});
    const auto actual = readNoiseSelection();
    return save.ok() && actual && actual->current == selection && actual->saved == selection;
}

MicError waitForXiphRnnRoute(const XiphRnnGraph& before) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + milliseconds(750);
    XiphRnnRoute route;
    do {
        const XiphRnnGraph now = readXiphRnnGraph();
        route = now.route;
        if (route == XiphRnnRoute::Unavailable) break;
        if (route == XiphRnnRoute::Active || route == XiphRnnRoute::Idle) {
            // A recorder can disappear during the switch. A surviving recorder
            // must regain its mic link before we report success.
            if (std::all_of(before.frameRecorders.begin(), before.frameRecorders.end(), [&](const std::string& id) {
                    return now.frameRecorders.count(id) || !now.recorders.count(id);
                })) return MicError::None;
        }
        std::this_thread::sleep_for(milliseconds(40));
    } while (steady_clock::now() < deadline);
    return route == XiphRnnRoute::Unavailable || route == XiphRnnRoute::Unknown
        ? MicError::WriteXiphRnnUnavailable : MicError::WriteXiphRnn;
}

MicError writeXiphRnnMode(bool onlyIfChanged) {
    constexpr int selection = static_cast<int>(NoiseMode::XiphRnn);
    const XiphRnnGraph before = readXiphRnnGraph();
    if (before.route == XiphRnnRoute::Unavailable || before.route == XiphRnnRoute::Unknown) {
        return MicError::WriteXiphRnnUnavailable;
    }
    const auto previous = readNoiseSelection();
    if (!previous) return MicError::WriteNs;
    if (onlyIfChanged && previous->current == selection && previous->saved == selection &&
        before.route != XiphRnnRoute::Unfiltered) return MicError::None;

    const CommandResult set = setNoiseSelection(selection);
    const MicError routeError = set.ok() ? waitForXiphRnnRoute(before) : MicError::WriteNs;
    auto actual = readNoiseSelection();
    if (!actual) actual = readNoiseSelection();
    if (routeError == MicError::None && actual && actual->current == selection) {
        if (actual->saved == selection) return MicError::None;
        // Check both values even if wpctl timed out after sending the save.
        runCommand({"wpctl", "settings", "--save", kNoiseModeKey});
        actual = readNoiseSelection();
        if (!actual) actual = readNoiseSelection();
        if (actual && actual->current == selection && actual->saved == selection) return MicError::None;
    }

    // Restore the live value after a failed switch or save, provided it is still ours.
    if (previous->current != selection && actual && actual->current == selection) {
        setNoiseSelection(previous->current);
        actual = readNoiseSelection();
        if (actual && actual->current == previous->current) {
            return routeError == MicError::None ? MicError::WriteNs : routeError;
        }
    }
    if (!actual || (actual->current == selection && previous->current != selection)) {
        std::fprintf(stderr, "[Noise filter] Could not confirm the previous noise mode was restored\n");
    }
    return routeError == MicError::None ? MicError::WriteNs : routeError;
}
}  // namespace

MicError writeNoiseMode(NoiseMode mode, const MicState& before, bool skip) {
    if (before.hasNoiseSelector) {
        if (mode == NoiseMode::XiphRnn) return writeXiphRnnMode(skip);
        const int selection = static_cast<int>(mode);
        if (skip && before.noiseMode() == mode) return MicError::None;
        const CommandResult result = setNoiseSelection(selection);
        if (result.ok() && saveNoiseSelection(selection)) return MicError::None;
        std::fprintf(stderr, "[Noise filter] %s (expected mode %d)\n",
                     describeCommand({"wpctl", "settings", kNoiseModeKey, std::to_string(selection)}, result).c_str(), selection);
        return MicError::WriteNs;
    }

    // During an upgrade the old tracker can keep handling its three modes until
    // WirePlumber reloads. Turn the old filter off before enabling another one.
    if (mode == NoiseMode::XiphRnn) return MicError::WriteXiphRnnUnavailable;
    if (mode == NoiseMode::FftV2) return MicError::WriteSteady;
    const bool ns = mode == NoiseMode::Valve;
    const bool steady = mode == NoiseMode::FftLegacy;
    if (steady && before.steadyMissing) return MicError::WriteSteady;
    const bool writeNs = !skip || !before.nsKnown || before.ns != ns;
    const bool writeSteady = (!before.steadyMissing && (!skip || !before.steadyKnown || before.steady != steady)) ||
                             (before.steadyLeftOn && !steady);
    if (!steady && writeSteady && !writeSetting(kSteadyNoiseKey, false)) return MicError::WriteSteady;
    if (writeNs && !writeSetting(kNoiseSuppressionKey, ns)) return MicError::WriteNs;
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
                text += noiseModeName(stage.name == "frame_mic_fft_v2" ? NoiseMode::FftV2 :
                                      stage.name == "frame_mic_xiphrnn" ? NoiseMode::XiphRnn : NoiseMode::FftLegacy);
                break;
            case ChainStage::Kind::Other: text += " → " + stage.name; break;
        }
    }
    return text + " → 出力";
}
