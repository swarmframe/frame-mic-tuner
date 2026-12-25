// ワーカースレッドの実装。
#include "mic_worker.h"
#include "diagnostics.h"
#include "live_noise.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

MicCommand MicCommand::applySettings(bool echo, std::optional<bool> autoGain, NoiseMode mode, bool withNsParams, double vad, double grace,
                                     double steadyDb, bool onlyIfChanged) {
    MicCommand command {Kind::ApplySettings};
    command.value = echo;
    command.autoGain = autoGain;
    command.mode = mode;
    command.withNsParams = withNsParams;
    command.vad = clampNsVad(vad);
    command.grace = clampNsGrace(grace);
    command.steadyDb = clampSteadyDb(steadyDb);
    command.onlyIfChanged = onlyIfChanged;
    return command;
}

MicCommand MicCommand::noiseMode(NoiseMode mode, double steadyDb) {
    MicCommand command {Kind::SetNoiseMode};
    command.mode = mode;
    command.steadyDb = clampSteadyDb(steadyDb);
    return command;
}

MicCommand MicCommand::setDefault(bool output, const AudioEndpoint& endpoint) {
    MicCommand command {output ? Kind::SetDefaultOutput : Kind::SetDefaultInput};
    command.nodeId = endpoint.nodeId;
    command.nodeName = endpoint.nodeName;
    return command;
}

namespace {

void logNoiseSelection(const char* source, NoiseMode requested, const MicState& readback, MicError error) {
    const char* result = "write_or_readback_failed";
    switch (error) {
        case MicError::None: result = "accepted"; break;
        case MicError::WriteXiphRnnUnavailable:
        case MicError::WriteFftUnavailable: result = "filter_unavailable"; break;
        case MicError::WriteNoiseNeedsRestart: result = "noise_schema_outdated"; break;
        case MicError::WriteNoiseSchemaUnavailable: result = "noise_schema_unavailable"; break;
        case MicError::WriteXiphRnn: result = "filter_activation_failed"; break;
        case MicError::WriteSteady: result = "steady_filter_failed"; break;
        default: break;
    }
    const char* route = "unknown";
    switch (readback.noiseRoute) {
        case NoiseRoute::Active: route = "active"; break;
        case NoiseRoute::Deferred: route = "deferred"; break;
        case NoiseRoute::Idle: route = "idle"; break;
        case NoiseRoute::Prepared: route = "prepared"; break;
        case NoiseRoute::Unavailable: route = "unavailable"; break;
        case NoiseRoute::Unfiltered: route = "unfiltered"; break;
        case NoiseRoute::Unknown: break;
    }
    diagnosticLog(error == MicError::None ? LOG_NOTICE : LOG_WARNING,
                  "event=filter.selection source=%s outcome=%s requested=%s readback=%s readback_route=%s",
                  source, result, noiseModeName(requested),
                  readback.nsKnown || readback.hasNoiseSelector ? noiseModeName(readback.noiseMode()) : "unknown", route);
}

/**
 * 出口とマイクの一覧を読む。pw-dump を読めなければ、既定の名前だけでも pw-metadata から入れておく
 * （名前の決まりでキーを作る。出口の設定はそれで続けられる）。
 * @return 一覧
 */
AudioDevices readDevicesWithFallback() {
    AudioDevices devices = readAudioDevices();
    if (devices.known && devices.defaultsKnown) return devices;
    std::string sink;
    std::string source;
    if (readDefaultNames(sink, source)) {
        devices.defaultsKnown = true;
        devices.defaultSinkName = sink;
        devices.defaultSourceName = source;
        devices.defaultOutputKey = sink.empty() ? std::string() : endpointKey(sink);
        devices.defaultInputKey = source.empty() ? std::string() : endpointKey(source);
    }
    return devices;
}

bool isLiveOutput(const std::string& key, const AudioDevices& known) {
    if (key.empty()) return true;
    std::string sink;
    std::string source;
    const bool readNames = readDefaultNames(sink, source);
    if (readNames && known.defaultsKnown && sink == known.defaultSinkName) {
        // Keep the graph's mapping for Valve wrappers whose names differ from their target's.
        return key == known.defaultOutputKey;
    }
    const AudioDevices live = readAudioDevices();
    if (live.defaultsKnown) {
        return (!readNames || sink == live.defaultSinkName) && key == live.defaultOutputKey;
    }
    return readNames && key == endpointKey(sink);
}

// registry の通知は既存のワーカーで処理する。音声ストリームもデータループも作らない。
class GraphMonitor {
public:
    GraphMonitor() { pw_init(nullptr, nullptr); }

    ~GraphMonitor() {
        disconnect();
        if (context_ != nullptr) pw_context_destroy(context_);
        if (loop_ != nullptr) pw_main_loop_destroy(loop_);
    }

    void connectIfDue() {
        const auto now = std::chrono::steady_clock::now();
        if (core_ != nullptr || now < retryAt_) return;
        retryAt_ = now + std::chrono::seconds(5);
        if (loop_ == nullptr) loop_ = pw_main_loop_new(nullptr);
        if (loop_ == nullptr) return;
        if (context_ == nullptr) {
            // This client only observes registry and metadata on its control loop.
            context_ = pw_context_new(pw_main_loop_get_loop(loop_),
                                      pw_properties_new("context.num-data-loops", "0", "module.rt", "false", nullptr), 0);
        }
        if (context_ == nullptr) return;
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) return;
        static const pw_core_events coreEvents = [] {
            pw_core_events events {};
            events.version = PW_VERSION_CORE_EVENTS;
            events.error = [](void* data, uint32_t id, int, int, const char*) {
                if (id == PW_ID_CORE) static_cast<GraphMonitor*>(data)->disconnected_ = true;
            };
            events.done = [](void* data, uint32_t id, int seq) {
                auto& monitor = *static_cast<GraphMonitor*>(data);
                if (id == PW_ID_CORE && monitor.pendingDefaults_ && seq == monitor.metadataSync_)
                    monitor.finishDefaultRead();
            };
            return events;
        }();
        pw_core_add_listener(core_, &coreListener_, &coreEvents, this);
        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        if (registry_ == nullptr) {
            disconnect();
            return;
        }

        static const pw_registry_events registryEvents = [] {
            pw_registry_events events {};
            events.version = PW_VERSION_REGISTRY_EVENTS;
            events.global = [](void* data, uint32_t id, uint32_t, const char* type, uint32_t version, const spa_dict* props) {
                if (props == nullptr) return;
                auto& monitor = *static_cast<GraphMonitor*>(data);
                if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
                    const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
                    if (name && std::strcmp(name, "default") == 0 && monitor.metadataId_ == SPA_ID_INVALID) {
                        monitor.metadataId_ = id;
                        monitor.metadataVersion_ = std::min(version, uint32_t{PW_VERSION_METADATA});
                        monitor.nextDefaultRead_ = Clock::now();
                    }
                    return;
                }
                if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
                const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
                if (name == nullptr) return;
                if (std::strcmp(name, kNsNodeName) == 0) {
                    monitor.nsNode_ = id;
                    monitor.nsChanged_ = true;
                }
                if (std::strcmp(name, kLiveNoiseCapture) == 0) {
                    monitor.liveNode_ = id;
                    monitor.nsChanged_ = monitor.changed_ = true;
                }
                for (size_t i = 0; i < kPlugins.size(); ++i) {
                    if (std::strcmp(name, noisePluginNode(kPlugins[i])) != 0) continue;
                    monitor.nodes_[i] = id;
                    monitor.changed_ = true;
                    break;
                }
            };
            events.global_remove = [](void* data, uint32_t id) {
                auto& monitor = *static_cast<GraphMonitor*>(data);
                if (id == monitor.metadataId_) monitor.clearDefaults();
                if (id == monitor.nsNode_) {
                    monitor.nsNode_ = SPA_ID_INVALID;
                    monitor.nsChanged_ = true;
                }
                if (id == monitor.liveNode_) {
                    monitor.liveNode_ = SPA_ID_INVALID;
                    monitor.nsChanged_ = monitor.changed_ = true;
                }
                const auto found = std::find(monitor.nodes_.begin(), monitor.nodes_.end(), id);
                if (found == monitor.nodes_.end()) return;
                *found = SPA_ID_INVALID;
                monitor.changed_ = true;
            };
            return events;
        }();
        if (pw_registry_add_listener(registry_, &registryListener_, &registryEvents, this) < 0) disconnect();
    }

    void poll() {
        if (core_ != nullptr) {
            pw_loop* loop = pw_main_loop_get_loop(loop_);
            pw_loop_enter(loop);
            // 既定の待ち時間を延ばさず、関係のない通知が多いときも書き込みに戻る。
            for (int i = 0; i < 8 && !disconnected_; ++i) {
                const int result = pw_loop_iterate(loop, 0);
                if (result < 0 && result != -EINTR) disconnected_ = true;
                if (result <= 0) break;
            }
            pw_loop_leave(loop);
            if (disconnected_) {
                disconnect();
                changed_ = true;
            }
        }
        const auto now = Clock::now();
        if (now >= defaultReadDeadline_) {
            // The metadata owner can leave this client waiting during a bind.
            // Drop that connection so repeated probes cannot pile up on it.
            disconnect();
            changed_ = true;
            retryAt_ = now + std::chrono::seconds(2);
            return;
        }
        if (now >= nextDefaultRead_ && !pendingDefaults_) readDefaults(now);
    }

    bool takeSteadyChange() { return std::exchange(changed_, false); }
    bool takeNsChange() { return std::exchange(nsChanged_, false); }
    bool takeDefaultUpdate() { return std::exchange(defaultsUpdated_, false); }
    bool defaultsReady() const { return activeDefaults_ != nullptr; }
    bool defaultNames(std::string& sink, std::string& source) const {
        if (!activeDefaults_) return false;
        sink = activeDefaults_->sink;
        source = activeDefaults_->source;
        return true;
    }
    bool hasNsNode() const { return nsNode_ != SPA_ID_INVALID || liveNode_ != SPA_ID_INVALID; }
    int fd() const { return core_ ? pw_loop_get_fd(pw_main_loop_get_loop(loop_)) : -1; }
    std::chrono::steady_clock::time_point nextWake() const {
        return core_ ? std::min(nextDefaultRead_, defaultReadDeadline_) : retryAt_;
    }
    bool hasNode(NoiseMode mode) const {
        if (liveNode_ != SPA_ID_INVALID) return true;
        if (!checksNoiseRoute(mode)) mode = NoiseMode::FftLegacy;
        const auto selected = std::find(kPlugins.begin(), kPlugins.end(), mode);
        return selected != kPlugins.end() && nodes_[selected - kPlugins.begin()] != SPA_ID_INVALID;
    }
    bool connected() const { return registry_ != nullptr; }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto kNoDeadline = Clock::time_point::max();
    static constexpr auto kDefaultReadTimeout = std::chrono::milliseconds(300);

    struct DefaultBinding {
        GraphMonitor* monitor;
        pw_metadata* metadata = nullptr;
        spa_hook listener {};
        std::string sink {};
        std::string source {};

        void close() {
            if (metadata) {
                spa_hook_remove(&listener);
                pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata));
                metadata = nullptr;
            }
            listener = {};
            sink.clear();
            source.clear();
        }
    };

    void readDefaults(Clock::time_point now) {
        nextDefaultRead_ = now + std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(MicWorker::kDefaultPollSec));
        // A new proxy gets the server's current properties. Keep the live
        // subscription until the sync confirms the replacement has caught up.
        pendingDefaults_ = activeDefaults_ == &defaults_[0] ? &defaults_[1] : &defaults_[0];
        auto& binding = *pendingDefaults_;
        binding.metadata = static_cast<pw_metadata*>(
            pw_registry_bind(registry_, metadataId_, PW_TYPE_INTERFACE_Metadata, metadataVersion_, 0));
        if (!binding.metadata) {
            failDefaultRead();
            return;
        }
        static const pw_metadata_events events = [] {
            pw_metadata_events e {};
            e.version = PW_VERSION_METADATA_EVENTS;
            e.property = [](void* data, uint32_t subject, const char* key, const char*, const char* value) {
                if (subject != PW_ID_CORE && !(subject == PW_ID_ANY && !key)) return 0;
                auto& binding = *static_cast<DefaultBinding*>(data);
                if (!key) {
                    if (binding.sink.empty() && binding.source.empty()) return 0;
                    binding.sink.clear();
                    binding.source.clear();
                } else {
                    std::string* name = nullptr;
                    if (std::strcmp(key, "default.audio.sink") == 0) name = &binding.sink;
                    if (std::strcmp(key, "default.audio.source") == 0) name = &binding.source;
                    if (!name) return 0;
                    auto next = value ? parseDefaultNodeName(value) : std::string();
                    if (*name == next) return 0;
                    *name = std::move(next);
                }
                auto& monitor = *binding.monitor;
                if (monitor.activeDefaults_ == &binding) monitor.defaultsUpdated_ = true;
                return 0;
            };
            return e;
        }();
        if (pw_metadata_add_listener(binding.metadata, &binding.listener, &events, &binding) < 0) {
            failDefaultRead();
            return;
        }
        metadataSync_ = pw_core_sync(core_, PW_ID_CORE, 0);
        if (metadataSync_ < 0) {
            failDefaultRead();
            return;
        }
        defaultReadDeadline_ = now + kDefaultReadTimeout;
    }

    void finishDefaultRead() {
        if (pw_proxy_get_bound_id(reinterpret_cast<pw_proxy*>(pendingDefaults_->metadata)) != metadataId_) {
            failDefaultRead();
            return;
        }
        if (activeDefaults_) activeDefaults_->close();
        activeDefaults_ = std::exchange(pendingDefaults_, nullptr);
        defaultReadDeadline_ = kNoDeadline;
        // Compare against the worker's published device state even if both
        // subscriptions agree. A previous graph refresh may have failed.
        defaultsUpdated_ = true;
    }

    void failDefaultRead() {
        if (pendingDefaults_) pendingDefaults_->close();
        pendingDefaults_ = nullptr;
        if (activeDefaults_) activeDefaults_->close();
        activeDefaults_ = nullptr;
        defaultReadDeadline_ = kNoDeadline;
        defaultsUpdated_ = true;
    }

    void clearDefaults() {
        if (metadataId_ != SPA_ID_INVALID) failDefaultRead();
        metadataId_ = SPA_ID_INVALID;
        nextDefaultRead_ = kNoDeadline;
    }

    void disconnect() {
        clearDefaults();
        if (registry_ != nullptr) {
            spa_hook_remove(&registryListener_);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
            registry_ = nullptr;
        }
        if (core_ != nullptr) {
            spa_hook_remove(&coreListener_);
            pw_core_disconnect(core_);
            core_ = nullptr;
        }
        nodes_.fill(SPA_ID_INVALID);
        if (hasNsNode()) nsChanged_ = true;
        nsNode_ = SPA_ID_INVALID;
        liveNode_ = SPA_ID_INVALID;
        disconnected_ = false;
    }

    pw_main_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_registry* registry_ = nullptr;
    spa_hook coreListener_ {};
    spa_hook registryListener_ {};
    std::array<DefaultBinding, 2> defaults_ {{{this}, {this}}};
    DefaultBinding* activeDefaults_ = nullptr;
    DefaultBinding* pendingDefaults_ = nullptr;
    uint32_t metadataId_ = SPA_ID_INVALID;
    uint32_t metadataVersion_ = 0;
    uint32_t nsNode_ = SPA_ID_INVALID;
    uint32_t liveNode_ = SPA_ID_INVALID;
    int metadataSync_ = -1;
    Clock::time_point nextDefaultRead_ = kNoDeadline;
    Clock::time_point defaultReadDeadline_ = kNoDeadline;
    bool defaultsUpdated_ = false;
    bool nsChanged_ = false;
    std::chrono::steady_clock::time_point retryAt_ {};
    static constexpr std::array<NoiseMode, 4> kPlugins = {
        NoiseMode::FftLegacy, NoiseMode::FftV2, NoiseMode::XiphRnn, NoiseMode::FftV3,
    };
    std::array<uint32_t, kPlugins.size()> nodes_ = {SPA_ID_INVALID, SPA_ID_INVALID, SPA_ID_INVALID, SPA_ID_INVALID};
    bool disconnected_ = false;
    bool changed_ = false;
};

}  // namespace

MicWorker::~MicWorker() {
    stop();
}

void MicWorker::wakeWorker() {
    // Called with mutex_ held. eventfd keeps a wake pending until poll reads it.
    if (wakeFd_ >= 0) {
        const uint64_t increment = 1;
        while (::write(wakeFd_, &increment, sizeof(increment)) < 0 && errno == EINTR) {}
    } else {
        wake_.notify_one();
    }
}

void MicWorker::start() {
    if (thread_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = false;
        wakeFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    }
    thread_ = std::thread([this] { run(); });
}

void MicWorker::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
        wakeWorker();
    }
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    if (wakeFd_ >= 0) {
        ::close(wakeFd_);
        wakeFd_ = -1;
    }
}

void MicWorker::setActive(bool active) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (active == active_) return;
    active_ = active;
    if (active) refreshNow_ = true;
    wakeWorker();
}

void MicWorker::refreshDevicesNow() {
    std::lock_guard<std::mutex> lock(mutex_);
    devicesNow_ = true;
    wakeWorker();
}

uint64_t MicWorker::request(MicCommand command) {
    constexpr size_t capacity = 32;
    constexpr size_t previewLimit = capacity / 2;
    const auto isSlider = [](const MicCommand& c) {
        return c.kind == MicCommand::Kind::SetNsParams || c.kind == MicCommand::Kind::SetSteadyDb;
    };
    std::lock_guard<std::mutex> lock(mutex_);
    const bool slider = isSlider(command);
    const bool final = slider && command.finalParams;
    if ((slider || command.kind == MicCommand::Kind::SetNoiseMode) && !queue_.empty()) {
        auto& pending = queue_.back();
        if (pending.command.kind == command.kind && pending.command.outputKey == command.outputKey &&
            (!pending.command.finalParams || final)) {
            pending.command = std::move(command);
            return pending.ticket;
        }
    }
    if (slider && !final && queue_.size() >= previewLimit) return 0;

    if (!final && queue_.size() >= capacity - 2) {
        // Two slots remain available for final slider values even when
        // regular commands arrive faster than the worker can service them.
        if (state_.writeError != MicError::WriteSettings) {
            state_.writeError = MicError::WriteSettings;
            ++version_;
        }
        return 0;
    }
    if (queue_.size() == capacity) {
        const auto preview = std::find_if(queue_.begin(), queue_.end(), [&](const auto& pending) {
            return isSlider(pending.command) && !pending.command.finalParams;
        });
        if (preview != queue_.end()) {
            queue_.erase(preview);
        } else {
            // A final slider value supersedes older values. Preserve the
            // newest final value of the other slider and all explicit commands.
            const auto other = std::find_if(queue_.rbegin(), queue_.rend(), [&](const auto& pending) {
                return pending.command.finalParams && pending.command.kind != command.kind;
            });
            const auto keep = other != queue_.rend() ? &*other : nullptr;
            const auto old = std::find_if(queue_.begin(), queue_.end(), [&](const auto& pending) {
                return pending.command.finalParams && &pending != keep;
            });
            queue_.erase(old);  // At least two queued commands are final.
        }
    }
    const uint64_t ticket = ++requested_;
    queue_.push_back({std::move(command), ticket});
    wakeWorker();
    return ticket;
}

uint64_t MicWorker::completed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return completed_;
}

void MicWorker::setDesiredNsParams(double vad, double grace) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        hasDesiredNs_ = true;
        desiredVad_ = clampNsVad(vad);
        desiredGrace_ = clampNsGrace(grace);
        desiredNsOutput_.clear();
        appliedNodeId_ = -1;  // まだかけていない
        wakeWorker();
    }
}

uint64_t MicWorker::snapshot(MicState& state) const {
    std::lock_guard<std::mutex> lock(mutex_);
    state = state_;
    return version_;
}

uint64_t MicWorker::version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return version_;
}

bool MicWorker::execute(const MicCommand& command, int nodeId) {
    switch (command.kind) {
        case MicCommand::Kind::SetEcho: return writeSetting(kEchoCancelKey, command.value);
        case MicCommand::Kind::SetGain: return writeSetting(kAutoGainKey, command.value);
        case MicCommand::Kind::SetNs: return writeSetting(kNoiseSuppressionKey, command.value);
        case MicCommand::Kind::SetAutostart: return writeAutostart(command.value);
        case MicCommand::Kind::SetNsParams: return writeNsParams(nodeId, command.vad, command.grace);
        case MicCommand::Kind::SetSteadyDb: break;  // run() で書き込むノードを確かめる
        case MicCommand::Kind::SetMute: return writeMute(command.value);
        case MicCommand::Kind::SetDefaultOutput: return writeDefaultNode(command.nodeId, command.nodeName, true);
        case MicCommand::Kind::SetDefaultInput: return writeDefaultNode(command.nodeId, command.nodeName, false);
        case MicCommand::Kind::ApplySettings:  // run() で書き込みを 1 つずつ扱う
        case MicCommand::Kind::SetNoiseMode: break;
    }
    return false;
}

void MicWorker::run() {
    // SIGTERM・SIGINT・SIGUSR1 はメインスレッドで受ける（子プロセスにはマスクを持ち越さない。command.cpp）
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr);

    using Clock = std::chrono::steady_clock;
    /**
     * 今から seconds 秒後の時刻。
     */
    const auto after = [](double seconds) {
        return Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    };
    GraphMonitor monitor;
    bool checkDefaults = false;
    bool steadyNodeChanged = false;
    uint64_t lastSkippedProfile = 0;
    std::string pendingNoiseOutput;
    std::optional<SavedNoiseFallback> savedNoiseFallback;
    NoiseMode pendingNoiseMode = NoiseMode::Off;
    MicError pendingNoiseError = MicError::None;
    Clock::time_point nextNoiseTry = Clock::now();
    const auto noiseSuperseded = [&](const std::string& outputKey) {
        std::lock_guard<std::mutex> guard(mutex_);
        return stop_ || std::any_of(queue_.begin(), queue_.end(), [&](const QueuedCommand& queued) {
            return queued.command.outputKey == outputKey &&
                (queued.command.kind == MicCommand::Kind::SetNoiseMode ||
                 (queued.command.kind == MicCommand::Kind::ApplySettings && !queued.command.onlyIfChanged));
        });
    };
    const auto checkSteadyNode = [&] {
        if (!monitor.takeSteadyChange()) return;
        steadyNodeChanged = true;
        if (!pendingNoiseOutput.empty() && monitor.hasNode(pendingNoiseMode)) nextNoiseTry = Clock::now();
        appliedSteady_ = {};
        hiddenSteady_ = {};
    };
    const auto isSteadyOutput = [this](const AudioDevices& devices) {
        return devices.defaultsKnown && !desiredSteadyOutput_.empty() && desiredSteadyOutput_ == devices.defaultOutputKey;
    };
    const auto isNsOutput = [this](const AudioDevices& devices) {
        return desiredNsOutput_.empty() || (devices.defaultsKnown && desiredNsOutput_ == devices.defaultOutputKey);
    };
    /**
     * 読んだ状態を覚える（mutex を持って呼ぶ）。画面に出す中身が変わったときだけ番号を進めて、描き直させる。
     */
    const auto store = [&](MicState fresh) {
        if (!sameSteadyNode(fresh.steadyParams, appliedSteady_)) {
            appliedSteady_ = {};
            hiddenSteady_ = {};
        }
        if (hasDesiredNs_ && hiddenNs_.nodeId >= 0) {
            const int hiddenNode = hiddenNs_.nodeId;
            showHiddenNs(fresh.nsParams, hiddenNs_, desiredVad_, desiredGrace_);
            if (hiddenNs_.nodeId < 0) {
                std::fprintf(stderr, "[ノイズ除去] ノード %d の読み返しが変わったので、読んだ値を出します\n", hiddenNode);
            }
        }
        if (hasDesiredSteady_ && hiddenSteady_.nodeId >= 0) {
            const int hiddenNode = hiddenSteady_.nodeId;
            showHiddenSteady(fresh.steadyParams, hiddenSteady_, desiredSteadyDb_);
            if (hiddenSteady_.nodeId < 0) {
                std::fprintf(stderr, "[一定の雑音] ノード %d の読み返しが変わったので、読んだ値を出します\n", hiddenNode);
            }
        }
        fresh.writesDone = completed_;
        fresh.lastSkippedWrite = lastSkippedWrite_;
        fresh.lastSkippedProfile = lastSkippedProfile;
        fresh.pendingNoiseOutput = pendingNoiseOutput;
        fresh.savedNoiseFallback = savedNoiseFallback;
        fresh.nsApplied = !hasDesiredNs_ || (fresh.nsParams.nodeKnown && appliedNodeId_ == fresh.nsParams.nodeId);
        fresh.steadyApplied = !hasDesiredSteady_ || sameSteadyNode(fresh.steadyParams, appliedSteady_);
        // 外から変えて設定に取り込む値も、同じ出口を使っている間はかけ直せるように覚える。
        if (hasDesiredSteady_ && fresh.steadyApplied && isSteadyOutput(fresh.devices) && fresh.steadyParams.dbKnown &&
            fresh.writeError == MicError::None) {
            desiredSteadyDb_ = clampSteadyDb(fresh.steadyParams.db);
        }
        if (fresh.writesDone != state_.writesDone || !sameMicState(fresh, state_)) ++version_;
        state_ = fresh;
    };
    /**
     * 書いた直後に読んだ値で、書いた値が隠れているかを覚える（mutex を持って呼ぶ）。
     * @param read 書いた直後に読んだ値
     * @param nodeId 書いたノードの id
     * @param vad 書いた判定の厳しさ（%）
     * @param grace 書いた余韻（ms）
     */
    const auto noteWrite = [this](const NsParams& read, int nodeId, double vad, double grace) {
        const bool wasHidden = hiddenNs_.nodeId >= 0 && hiddenNs_.nodeId == nodeId;
        const NsHiddenWrite hidden = noteNsWrite(read, nodeId, vad, grace);
        // 隠れたままもう一度書いた（バーを動かしている途中）ときは、最初に見た前の値を持ち続ける
        if (!(wasHidden && hidden.nodeId >= 0)) hiddenNs_ = hidden;
        if (hidden.nodeId >= 0 && !wasHidden) {
            std::fprintf(stderr,
                         "[ノイズ除去] ノード %d の読み返しが前の値（%.0f%% / %.0fms）のままです。PipeWire はマイクを使い始めると"
                         "書いた値をかけるので、それまでは書いた値を出します\n",
                         nodeId, hidden.staleVad, hidden.staleGrace);
        }
    };
    /**
     * 一定の雑音を消す強さで、書いた値が隠れているかを覚える（noteWrite と同じ。mutex を持って呼ぶ）。
     * @param read 書いた直後に読んだ値
     * @param nodeId 書いたノードの id
     * @param db 書いた強さ（dB）
     */
    const auto noteSteady = [this](const SteadyParams& read, int nodeId, double db) {
        const bool wasHidden = hiddenSteady_.nodeId >= 0 && hiddenSteady_.nodeId == nodeId;
        const SteadyHiddenWrite hidden = noteSteadyWrite(read, nodeId, db);
        if (!(wasHidden && hidden.nodeId >= 0)) hiddenSteady_ = hidden;
        if (hidden.nodeId >= 0 && !wasHidden) {
            std::fprintf(stderr,
                         "[一定の雑音] ノード %d の読み返しが前の値（%.0f dB）のままです。PipeWire はマイクを使い始めると"
                         "書いた値をかけるので、それまでは書いた値を出します\n",
                         nodeId, hidden.staleDb);
        }
    };
    /**
     * 一定の雑音を消す強さの「かけたい値」があり、ノードがまだかけていないもの（見つかったばかり・サービスが起動し直した）なら、
     * かけて読み直す。mutex を持って呼び、実行の間だけ外す。
     * @param fresh 読んだばかりの値（かけたら強さを読み直した値に置き換える）
     * @param lock 持っている mutex
     */
    const auto applyDesiredSteadyIfNeeded = [&](MicState& fresh, std::unique_lock<std::mutex>& lock) {
        SteadyParams& params = fresh.steadyParams;
        if (!hasDesiredSteady_ || !isSteadyOutput(fresh.devices) || fresh.noiseMode() == NoiseMode::XiphRnn ||
            !params.nodeKnown || sameSteadyNode(params, appliedSteady_)) return;
        if (!needSteadyWrite(params, desiredSteadyDb_, true, hiddenSteady_)) {
            appliedSteady_ = params;
            return;
        }
        const int nodeId = params.nodeId;
        appliedSteady_ = {};
        hiddenSteady_ = {};
        const double db = desiredSteadyDb_;
        const std::string output = desiredSteadyOutput_;
        lock.unlock();
        std::fprintf(stderr, "[一定の雑音] ノード %d に保存した値をかけます（%.0f dB）\n", nodeId, db);
        const bool ok = isLiveOutput(output, fresh.devices) && writeSteadyParams(nodeId, db, params.control);
        SteadyParams readback = ok ? readSteadyParams(fresh.noiseMode(), fresh.liveNoise) : params;
        lock.lock();
        if (ok && sameSteadyNode(readback, params)) {
            appliedSteady_ = readback;
            noteSteady(readback, nodeId, db);
        }
        params = std::move(readback);
    };
    /**
     * かけたい値があり、ノードがまだかけていないもの（見つかったばかり・作り直された）なら、かけて読み直す。
     * mutex を持って呼び、実行の間だけ外す。
     * @param fresh 読んだばかりの状態（かけたら強さを読み直した値に置き換える）
     * @param lock 持っている mutex
     */
    const auto applyDesiredIfNeeded = [&](MicState& fresh, std::unique_lock<std::mutex>& lock) {
        NsParams& params = fresh.nsParams;
        if (!hasDesiredNs_ || !isNsOutput(fresh.devices) || !params.nodeKnown || params.nodeId == appliedNodeId_) return;
        const int nodeId = params.nodeId;
        const double vad = desiredVad_;
        const double grace = desiredGrace_;
        const std::string output = desiredNsOutput_;
        lock.unlock();
        std::fprintf(stderr, "[ノイズ除去] ノード %d に保存した値をかけます（%.0f%% / %.0fms）\n", nodeId, vad, grace);
        const bool ok = isLiveOutput(output, fresh.devices) && writeNsParams(nodeId, vad, grace);
        const NsParams readback = ok ? readNsParams(fresh.usesLiveNsControls()) : params;
        lock.lock();
        if (ok && readback.nodeKnown && readback.nodeId == nodeId) {
            appliedNodeId_ = nodeId;
            noteWrite(readback, nodeId, vad, grace);
        }
        params = readback;
    };

    Clock::time_point nextRefresh = Clock::now();
    Clock::time_point nextAutostart = Clock::now();
    Clock::time_point nextApplyTry = Clock::now();
    Clock::time_point nextDevices = Clock::now();
    Clock::time_point nextDefaultPoll = after(kDefaultPollSec);
    Clock::time_point nextSettingsPoll = nextDefaultPoll;
    bool initial = true;  // 始めた直後に 1 回、設定と一覧をまとめて読む（メインが今の出口の設定をかけるため）
    constexpr int settingsRetryLimit = 10;
    int settingsRetries = settingsRetryLimit;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_) {
        lock.unlock();
        monitor.connectIfDue();
        monitor.poll();
        lock.lock();
        if (stop_) break;
        checkDefaults |= monitor.takeDefaultUpdate();
        if (monitor.takeNsChange()) {
            appliedNodeId_ = -1;
            hiddenNs_ = {};
            nextApplyTry = Clock::now();
        }
        checkSteadyNode();
        if (!checkDefaults && !queue_.empty()) {
            // 書き込み → すぐ読み直し
            const auto pending = std::move(queue_.front());
            queue_.pop_front();
            const MicCommand& command = pending.command;
            const bool isNsParams = command.kind == MicCommand::Kind::SetNsParams;
            const bool isSteadyDb = command.kind == MicCommand::Kind::SetSteadyDb;
            const bool isApplyParams = command.kind == MicCommand::Kind::ApplySettings && command.withNsParams;
            const MicState before = state_;
            const bool refreshSteady = command.finalParams || steadyNodeChanged || !before.steadyParams.nodeKnown;
            lock.unlock();
            int nodeId = before.nsParams.nodeId;
            if (isNsParams && (command.finalParams || !before.nsParams.nodeKnown)) nodeId = readNsParams(before.usesLiveNsControls()).nodeId;
            SteadyParams steadyTarget;
            if (isSteadyDb) steadyTarget = refreshSteady ? readSteadyParams(before.noiseMode(), before.liveNoise) : before.steadyParams;

            // Recheck after resolving slider targets. The queue can run before the default-device poll.
            const bool outputMatches = isLiveOutput(command.outputKey, before.devices);
            lock.lock();
            if (stop_) break;
            if (!outputMatches) {
                if (command.kind == MicCommand::Kind::SetNoiseMode || command.kind == MicCommand::Kind::ApplySettings)
                    diagnosticLog(LOG_NOTICE, "event=filter.selection_skipped reason=output_no_longer_verified requested=%s",
                                  noiseModeName(command.mode));
                lastSkippedWrite_ = completed_ = pending.ticket;
                MicState fresh = state_;
                // Keep later writes and OutputSync from using this unverified output.
                fresh.devices.defaultsKnown = false;
                nextDefaultPoll = after(kDefaultPollSec);
                if (command.kind == MicCommand::Kind::ApplySettings && command.onlyIfChanged) {
                    lastSkippedProfile = pending.ticket;
                }
                store(std::move(fresh));
                continue;
            }
            if (command.kind == MicCommand::Kind::SetNoiseMode || command.kind == MicCommand::Kind::ApplySettings) {
                if (command.mode != pendingNoiseMode || command.outputKey != pendingNoiseOutput) {
                    pendingNoiseOutput.clear();
                    pendingNoiseError = MicError::None;
                }
            }
            if (isNsParams || isApplyParams) {
                // 書いた値が、これからの「かけたい値」になる
                hasDesiredNs_ = true;
                desiredVad_ = clampNsVad(command.vad);
                desiredGrace_ = clampNsGrace(command.grace);
                desiredNsOutput_ = command.outputKey;
                appliedNodeId_ = -1;
            }
            if (isSteadyDb || isApplyParams || (command.kind == MicCommand::Kind::SetNoiseMode && isFft(command.mode))) {
                hasDesiredSteady_ = true;
                desiredSteadyDb_ = clampSteadyDb(command.steadyDb);
                desiredSteadyOutput_ = command.outputKey.empty() ? before.devices.defaultOutputKey : command.outputKey;
                appliedSteady_ = {};
            }
            const NsHiddenWrite hidden = hiddenNs_;
            const SteadyHiddenWrite hiddenSteady = hiddenSteady_;
            lock.unlock();
            bool superseded = false;
            const auto cancelled = [&] { return superseded = superseded || noiseSuperseded(command.outputKey); };
            if (command.kind == MicCommand::Kind::SetNoiseMode) {
                std::optional<NoiseMode> fallback;
                const MicError error = writeNoiseMode(command.mode, before, false, command.steadyDb, &fallback, cancelled);
                if (superseded) {
                    lock.lock();
                    lastSkippedWrite_ = completed_ = pending.ticket;
                    store(state_);
                    continue;
                }
                MicState fresh = readMicState(true);
                logNoiseSelection("panel", command.mode, fresh, error);
                fresh.devices = before.devices;
                lock.lock();
                fresh.writeError = error;
                if (fallback && !command.outputKey.empty()) {
                    savedNoiseFallback = SavedNoiseFallback{pending.ticket, command.outputKey, *fallback};
                } else if (error == MicError::None && savedNoiseFallback && savedNoiseFallback->outputKey == command.outputKey) {
                    savedNoiseFallback.reset();
                }
                if (!pendingNoiseOutput.empty()) {
                    pendingNoiseError = error;
                    if (error == MicError::None || fallback) pendingNoiseOutput.clear();
                    nextNoiseTry = after(kApplyRetrySec);
                }
                if (error == MicError::None) applyDesiredSteadyIfNeeded(fresh, lock);
                completed_ = pending.ticket;
                store(fresh);
                nextRefresh = after(kRefreshSec);
                nextAutostart = after(kAutostartRefreshSec);
                continue;
            }
            if (command.kind == MicCommand::Kind::ApplySettings) {
                // 出口の設定: 自動音量調整 → エコー除去 → ノイズ除去 → 強さの順に書き、書き終わってから 1 回だけ読み直す
                // （途中の値を表示しない。自動音量調整を先に書くのは、エコー除去を入れるときに切りたい方が一瞬でも入らないため）。
                // 片方が失敗しても、ほかは書く。自動の切り替えでは、今と同じものは書かない
                const bool skip = command.onlyIfChanged;
                bool gainOk = true;
                bool echoOk = true;
                bool paramsOk = true;
                int appliedNode = -1;
                bool wroteParams = false;
                SteadyParams steadyTarget;
                bool wroteSteady = false;
                // 自動音量調整の設定が無い（Frame をまだ再起動していない）ときは書かない（使えるようになるまでオン）
                if (command.autoGain && !before.gainMissing &&
                    (!skip || !before.gainKnown || before.gain != *command.autoGain)) {
                    gainOk = writeSetting(kAutoGainKey, *command.autoGain);
                }
                if (!skip || !before.echoKnown || before.echo != command.value) {
                    echoOk = writeSetting(kEchoCancelKey, command.value);
                }
                const auto strength = command.withNsParams ? std::optional<double>{command.steadyDb} : std::nullopt;
                const MicError noiseError = writeNoiseMode(command.mode, before, skip, strength, nullptr, cancelled);
                if (superseded) {
                    lock.lock();
                    completed_ = pending.ticket;
                    store(state_);
                    continue;
                }
                if (command.withNsParams) {
                    const NsParams now = readNsParams(before.usesLiveNsControls());
                    if (now.nodeKnown) {
                        if (!needNsWrite(now, command.vad, command.grace, skip, hidden)) {
                            appliedNode = now.nodeId;
                        } else {
                            paramsOk = writeNsParams(now.nodeId, command.vad, command.grace);
                            if (paramsOk) appliedNode = now.nodeId;
                            wroteParams = paramsOk;
                        }
                    }
                    // ノードがまだ無いときは、見つかりしだいかける（起動直後の 5 秒おきの試し）
                    const SteadyParams steadyNow = command.mode == NoiseMode::XiphRnn || noiseError != MicError::None
                        ? SteadyParams{} : readSteadyParams(command.mode, before.liveNoise);
                    if (steadyNow.nodeKnown) {
                        if (!needSteadyWrite(steadyNow, command.steadyDb, skip, hiddenSteady)) {
                            steadyTarget = steadyNow;
                        } else {
                            const bool ok = writeSteadyParams(steadyNow.nodeId, command.steadyDb, steadyNow.control);
                            if (ok) steadyTarget = steadyNow;
                            wroteSteady = ok;
                            paramsOk = paramsOk && ok;
                        }
                    }
                    // frame-mic-tuner-denoise.service が動いていないときは、動きだしてノードが見つかりしだいかける
                }
                MicState fresh = readMicState(true);
                if (!skip || command.mode != before.noiseMode() || noiseError != MicError::None)
                    logNoiseSelection("profile", command.mode, fresh, noiseError);
                fresh.devices = before.devices;
                lock.lock();
                if (noiseError == MicError::None && savedNoiseFallback && savedNoiseFallback->outputKey == command.outputKey) {
                    savedNoiseFallback.reset();
                }
                if (checksNoiseRoute(command.mode) || before.liveNoise) {
                    pendingNoiseOutput = noiseError == MicError::None ? "" : command.outputKey;
                    pendingNoiseMode = command.mode;
                    pendingNoiseError = noiseError;
                    nextNoiseTry = after(kApplyRetrySec);
                }
                if (fresh.nsParams.nodeKnown && fresh.nsParams.nodeId == appliedNode) appliedNodeId_ = appliedNode;
                if (wroteParams) noteWrite(fresh.nsParams, appliedNode, command.vad, command.grace);
                if (sameSteadyNode(fresh.steadyParams, steadyTarget)) {
                    appliedSteady_ = steadyTarget;
                    if (wroteSteady) noteSteady(fresh.steadyParams, steadyTarget.nodeId, command.steadyDb);
                }
                const bool noiseOk = noiseError == MicError::None;
                if (echoOk && noiseOk && gainOk) {
                    fresh.writeError = paramsOk ? MicError::None : MicError::WriteNsParams;
                } else if (!echoOk && !noiseOk) {
                    fresh.writeError = MicError::WriteSettings;
                } else if (!echoOk) {
                    fresh.writeError = MicError::WriteEcho;
                } else if (!noiseOk) {
                    fresh.writeError = noiseError;
                } else {
                    fresh.writeError = MicError::WriteGain;
                }
                completed_ = pending.ticket;
                store(fresh);
                nextRefresh = after(kRefreshSec);
                nextAutostart = after(kAutostartRefreshSec);
                continue;
            }
            bool ok = isSteadyDb ? writeSteadyParams(steadyTarget.nodeId, command.steadyDb, steadyTarget.control)
                                 : execute(command, nodeId);
            const bool isDefault = command.kind == MicCommand::Kind::SetDefaultOutput ||
                                   command.kind == MicCommand::Kind::SetDefaultInput;
            MicState fresh;
            if (isNsParams) {
                // 強さを変えたときは、その値だけ読み直す（バーを動かしている間に重いものを読まない）
                fresh = before;
                fresh.nsParams = readNsParams(before.usesLiveNsControls());
            } else if (isSteadyDb) {
                fresh = before;
                fresh.steadyParams = readSteadyParams(before.noiseMode(), before.liveNoise);
            } else {
                fresh = readMicState(true);
                // 既定を切り替えたときは、一覧も読み直す（メインが新しい出口の設定をかける）
                fresh.devices = isDefault ? readDevicesWithFallback() : before.devices;
            }
            lock.lock();
            if (isNsParams) {
                ok = ok && fresh.nsParams.nodeKnown && fresh.nsParams.nodeId == nodeId;
                if (ok) {
                    appliedNodeId_ = nodeId;
                    noteWrite(fresh.nsParams, nodeId, command.vad, command.grace);
                } else {
                    hiddenNs_ = {};
                }
            }
            if (isSteadyDb) {
                ok = ok && sameSteadyNode(fresh.steadyParams, steadyTarget);
                if (ok) {
                    if (!sameSteadyNode(before.steadyParams, steadyTarget)) hiddenSteady_ = {};
                    appliedSteady_ = steadyTarget;
                    noteSteady(fresh.steadyParams, steadyTarget.nodeId, command.steadyDb);
                } else {
                    hiddenSteady_ = {};
                }
            }
            if (ok) {
                fresh.writeError = MicError::None;
            } else {
                switch (command.kind) {
                    case MicCommand::Kind::SetNsParams: fresh.writeError = MicError::WriteNsParams; break;
                    case MicCommand::Kind::SetSteadyDb: fresh.writeError = MicError::WriteSteadyDb; break;
                    case MicCommand::Kind::SetGain: fresh.writeError = MicError::WriteGain; break;
                    case MicCommand::Kind::SetMute:
                        fresh.writeError = command.value ? MicError::WriteMuteOn : MicError::WriteMute;
                        break;
                    case MicCommand::Kind::SetAutostart: fresh.writeError = MicError::WriteAutostart; break;
                    case MicCommand::Kind::SetDefaultOutput: fresh.writeError = MicError::WriteOutput; break;
                    case MicCommand::Kind::SetDefaultInput: fresh.writeError = MicError::WriteInput; break;
                    default: fresh.writeError = MicError::WriteSettings; break;
                }
            }
            completed_ = pending.ticket;
            store(fresh);
            if (!isNsParams && !isSteadyDb) {
                nextRefresh = after(kRefreshSec);
                nextAutostart = after(kAutostartRefreshSec);
            }
            if (isDefault) nextDevices = after(kDevicesRefreshSec);
            continue;
        }
        const Clock::time_point now = Clock::now();
        const bool settingsReady = state_.echoKnown && state_.nsKnown;
        if (settingsReady) settingsRetries = settingsRetryLimit;
        const bool retrySettings = settingsRetries > 0 && !settingsReady &&
                                   state_.readError != MicError::FirstInstallNeedsRestart;
        const bool settingsRetryDue = retrySettings && now >= nextSettingsPoll;
        if (initial || refreshNow_ || (active_ && now >= nextRefresh) || settingsRetryDue) {
            // 自動起動の状態（systemctl）はめったに変わらないので、開いた直後と 5 秒おきだけ読む。
            // 出口とマイクの一覧（pw-dump）は、開いた直後と 5 秒おき・頼まれたとき
            const bool withAutostart = initial || refreshNow_ || now >= nextAutostart;
            const bool withDevices = initial || refreshNow_ || devicesNow_ || steadyNodeChanged || now >= nextDevices;
            steadyNodeChanged = false;
            initial = false;
            refreshNow_ = false;
            devicesNow_ = false;
            const AudioDevices previousDevices = state_.devices;
            lock.unlock();
            MicState fresh = readMicState(withAutostart);
            fresh.devices = withDevices ? readDevicesWithFallback() : previousDevices;
            lock.lock();
            // ノードが作り直されていたら、保存した値をかけ直す。
            applyDesiredIfNeeded(fresh, lock);
            applyDesiredSteadyIfNeeded(fresh, lock);
            if (withAutostart) {
                nextAutostart = after(kAutostartRefreshSec);
            } else {
                fresh.autostart = state_.autostart;
            }
            if (withDevices) {
                nextDevices = after(kDevicesRefreshSec);
                nextDefaultPoll = after(kDefaultPollSec);
            }
            fresh.writeError = state_.writeError;  // 書き込みの失敗は、次に書き込みが成功するまで出しておく
            store(fresh);
            nextRefresh = after(kRefreshSec);
            nextSettingsPoll = after(kDefaultPollSec);
            if (settingsRetryDue) --settingsRetries;
            continue;
        }
        if (devicesNow_) {
            // 選ぶ画面を開いた: 一覧だけ読み直す
            devicesNow_ = false;
            lock.unlock();
            const AudioDevices devices = readDevicesWithFallback();
            lock.lock();
            MicState fresh = state_;
            fresh.devices = devices;
            store(fresh);
            nextDevices = after(kDevicesRefreshSec);
            nextDefaultPoll = after(kDefaultPollSec);
            continue;
        }
        const bool pollDefaults = !monitor.defaultsReady() || !state_.devices.defaultsKnown;
        if (checkDefaults || (pollDefaults && now >= nextDefaultPoll)) {
            const bool lostMetadata = checkDefaults && !monitor.defaultsReady();
            checkDefaults = false;
            nextDefaultPoll = after(kDefaultPollSec);
            lock.unlock();
            std::string sink;
            std::string source;
            const bool ok = monitor.defaultNames(sink, source) || readDefaultNames(sink, source);
            lock.lock();
            const AudioDevices& known = state_.devices;
            if (!ok) {
                if (lostMetadata && known.defaultsKnown) {
                    MicState fresh = state_;
                    fresh.devices.defaultsKnown = false;
                    store(std::move(fresh));
                }
                continue;
            }
            const bool sameNames = sink == known.defaultSinkName && source == known.defaultSourceName;
            const bool same = known.defaultsKnown && sameNames;
            if (!same) {
                if (!sameNames) {
                    diagnosticLog(LOG_NOTICE, "event=mic.default_changed output=%s input=%s",
                                  sink.empty() ? "none" : sink.c_str(), source.empty() ? "none" : source.c_str());
                }
                lock.unlock();
                MicState fresh = readMicState(false);
                fresh.devices = readDevicesWithFallback();
                lock.lock();
                applyDesiredIfNeeded(fresh, lock);
                applyDesiredSteadyIfNeeded(fresh, lock);
                fresh.autostart = state_.autostart;
                fresh.writeError = state_.writeError;
                store(fresh);
                steadyNodeChanged = false;
                nextDevices = after(kDevicesRefreshSec);
                continue;
            }
        }
        if (std::exchange(steadyNodeChanged, false)) {
            MicState fresh = state_;
            lock.unlock();
            fresh.steadyParams = monitor.hasNode(fresh.noiseMode())
                ? readSteadyParams(fresh.noiseMode(), fresh.liveNoise) : SteadyParams{};
            lock.lock();
            applyDesiredSteadyIfNeeded(fresh, lock);
            store(fresh);
            continue;
        }
        // 起動した直後: 保存した値をまだかけていなければ、ノードが見つかるまで 5 秒おきに試す（かけたら止める）。
        // 一定の雑音を消すは、設定がある（入れて Frame を再起動した）ときだけ試す（サービスが動きだすのを待つ）
        const bool nsPending = hasDesiredNs_ && appliedNodeId_ < 0 && isNsOutput(state_.devices) &&
                               (monitor.hasNsNode() || !monitor.connected());
        // registry がつながっている間は、ノードが現れる通知を待つ。失敗した書き込みは同じ間隔で試し直す。
        const NoiseMode mode = state_.noiseMode();
        const bool steadyPending = mode != NoiseMode::XiphRnn && hasDesiredSteady_ && !appliedSteady_.nodeKnown && state_.steadyKnown &&
                                   isSteadyOutput(state_.devices) && !steadyNodeChanged &&
                                   (monitor.hasNode(mode) || !monitor.connected());
        const bool applyPending = nsPending || steadyPending;
        const bool waitingForSchema = pendingNoiseError == MicError::WriteNoiseNeedsRestart ||
                                      pendingNoiseError == MicError::WriteNoiseSchemaUnavailable;
        const bool waitingForFilter = pendingNoiseError == MicError::WriteXiphRnnUnavailable ||
                                      pendingNoiseError == MicError::WriteFftUnavailable;
        // A settings reload can leave the filter nodes and default devices unchanged.
        const bool retryNoise = !pendingNoiseOutput.empty() && pendingNoiseOutput == state_.devices.defaultOutputKey &&
                                (waitingForSchema || (waitingForFilter &&
                                 (monitor.hasNode(pendingNoiseMode) || !monitor.connected())));
        if (retryNoise && now >= nextNoiseTry) {
            const MicState before = state_;
            MicState fresh = before;
            const auto strength = isSteadyOutput(before.devices) && hasDesiredSteady_
                ? std::optional<double>{desiredSteadyDb_} : std::nullopt;
            lock.unlock();
            const bool sameOutput = isLiveOutput(pendingNoiseOutput, before.devices);
            if (sameOutput) {
                const MicState settings = waitingForSchema || !before.hasNoiseSelector ? readMicSettings() : before;
                bool superseded = false;
                const auto cancelled = [&] { return superseded = superseded || noiseSuperseded(pendingNoiseOutput); };
                const MicError error = writeNoiseMode(pendingNoiseMode, settings, true, strength, nullptr, cancelled);
                if (superseded) {
                    lock.lock();
                    nextNoiseTry = after(kApplyRetrySec);
                    continue;
                }
                if (error != pendingNoiseError) {
                    fresh = readMicState(false);
                    logNoiseSelection("retry", pendingNoiseMode, fresh, error);
                }
                fresh.devices = before.devices;
                fresh.autostart = before.autostart;
                fresh.writeError = before.writeError == pendingNoiseError ? error : before.writeError;
                if (fresh.writeError == MicError::None) fresh.writeError = error;
                pendingNoiseError = error;
            }
            lock.lock();
            nextNoiseTry = after(kApplyRetrySec);
            if (sameOutput) {
                if (pendingNoiseError == MicError::None) {
                    pendingNoiseOutput.clear();
                    applyDesiredSteadyIfNeeded(fresh, lock);
                }
                store(fresh);
            } else {
                checkDefaults = true;
            }
            continue;
        }
        if (applyPending && now >= nextApplyTry) {
            const bool live = state_.liveNoise;
            const bool liveNs = state_.usesLiveNsControls();
            lock.unlock();
            NsParams params = nsPending ? readNsParams(liveNs) : NsParams();
            SteadyParams steadyParams = steadyPending ? readSteadyParams(mode, live) : SteadyParams();
            lock.lock();
            if (nsPending) {
                MicState fresh = state_;
                fresh.nsParams = params;
                applyDesiredIfNeeded(fresh, lock);
                if (appliedNodeId_ >= 0) store(fresh);
            }
            if (steadyPending) {
                MicState fresh = state_;
                fresh.steadyParams = std::move(steadyParams);
                applyDesiredSteadyIfNeeded(fresh, lock);
                store(fresh);
            }
            nextApplyTry = after(kApplyRetrySec);
            continue;
        }
        Clock::time_point wakeAt = monitor.nextWake();
        if (pollDefaults) wakeAt = std::min(wakeAt, nextDefaultPoll);
        if (retrySettings) wakeAt = std::min(wakeAt, nextSettingsPoll);
        if (active_) wakeAt = std::min(wakeAt, nextRefresh);
        if (applyPending) wakeAt = std::min(wakeAt, nextApplyTry);
        if (retryNoise) wakeAt = std::min(wakeAt, nextNoiseTry);
        if (wakeFd_ < 0) {
            wake_.wait_until(lock, std::min(wakeAt, after(kDefaultPollSec)));
            continue;
        }

        // Wait for PipeWire events, a UI request, or the next snapshot deadline.
        const int timeoutMs = wakeAt == Clock::time_point::max() ? -1 : static_cast<int>(
            std::max<int64_t>(0, std::chrono::ceil<std::chrono::milliseconds>(wakeAt - Clock::now()).count()));
        pollfd fds[] = {{wakeFd_, POLLIN, 0}, {monitor.fd(), POLLIN, 0}};
        lock.unlock();
        if (::poll(fds, 2, timeoutMs) > 0 && (fds[0].revents & POLLIN)) {
            uint64_t increment;
            while (::read(wakeFd_, &increment, sizeof(increment)) < 0 && errno == EINTR) {}
        }
        lock.lock();
    }
}
