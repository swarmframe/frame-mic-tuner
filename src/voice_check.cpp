// 声のチェックの実装。
#include "voice_check.h"
#include "diagnostics.h"
#include "live_noise.h"
#include "noise_route.h"
#include "voice_export.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>
#include <spa/pod/parser.h>

#include <pthread.h>
#include <dlfcn.h>
#include <signal.h>
#include <time.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <string_view>
#include <utility>

namespace {

constexpr size_t kRecordFrames = static_cast<size_t>(kVoiceMaxSec * kVoiceRate);
constexpr size_t kMinClipFrames = static_cast<size_t>(0.2 * kVoiceRate);
constexpr size_t kMuteCheckFrames = kVoiceRate / 50;
constexpr int64_t kMuteCheckTimeoutNs = 100'000'000;
constexpr size_t kVoiceWarmFrames = 5 * kVoiceRate / 4;
constexpr size_t kRecordRewindFrames = kVoiceRate / 4;
constexpr size_t kCaptureHistoryFrames = static_cast<size_t>(kVoiceRecordRequestSec * kVoiceRate) +
                                        kVoiceWarmFrames + kRecordRewindFrames;
constexpr size_t voiceWarmFrames(NoiseMode mode) {
    if (mode == NoiseMode::Off) return 0;
    if (mode == NoiseMode::FftV3) return kVoiceWarmFrames;
    if (mode == NoiseMode::FftV2) return 65 * kVoiceRate / 100;
    return kVoiceRate / 4;
}

constexpr bool sharedCaptureCoversPress(double matchedAt, double pressedAt, bool allowLaterMatch) {
    return pressedAt <= 0.0 || matchedAt <= pressedAt || allowLaterMatch;
}

static_assert(!sharedCaptureCoversPress(2.0, 1.0, false));
static_assert(sharedCaptureCoversPress(2.0, 2.0, false));
static_assert(sharedCaptureCoversPress(2.0, 0.0, false));
static_assert(sharedCaptureCoversPress(2.0, 1.0, true));
constexpr std::string_view kFramePublicMic = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
static_assert(std::atomic<pw_stream*>::is_always_lock_free &&
              std::atomic<size_t>::is_always_lock_free && std::atomic<int>::is_always_lock_free &&
              std::atomic<bool>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free &&
              std::atomic<unsigned>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free &&
              std::atomic<double>::is_always_lock_free);

void setRecordingNoise(VoiceClip& clip, const MicState& settings, NoiseMode mode, const OutputProfile* profile = nullptr) {
    clip.noiseMode = mode;
    const bool current = mode == settings.noiseMode();
    clip.nsParamsKnown = profile || (current && settings.nsParams.vadKnown && settings.nsParams.graceKnown);
    clip.nsVad = profile ? profile->nsVad : settings.nsParams.vad;
    clip.nsGrace = profile ? profile->nsGrace : settings.nsParams.grace;
    clip.steadyDbKnown = profile || (current && settings.steadyParams.dbKnown);
    clip.steadyDb = profile ? profile->steadyDb : settings.steadyParams.db;
}
/** 再生を出し切ってから drained が来なくても片付けるまでの秒数。 */
constexpr double kDrainTimeoutSec = 2.0;
/** 接続待ちや、音声データが来なくなったときに待つ長さ（秒）。 */
constexpr double kNoProgressSec = 3.0;

/**
 * 単調増加の時計で今の時刻を秒で返す。
 * @return 秒
 */
double nowSeconds() {
    // サスペンド中も進む単調時計。復帰後に切れたストリームをそのまま待たない。
    timespec now {};
    clock_gettime(CLOCK_BOOTTIME, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

double monotonicSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool streamFailed(pw_stream_state previous, pw_stream_state state) {
    return state == PW_STREAM_STATE_ERROR ||
           (state == PW_STREAM_STATE_UNCONNECTED && previous != PW_STREAM_STATE_UNCONNECTED);
}

/**
 * PipeWire のライブラリを 1 回だけ初期化する。
 */
void initPipeWireOnce() {
    static bool done = false;
    if (done) return;
    pw_init(nullptr, nullptr);
    done = true;
}

/**
 * 録った音から、区間ごとのピーク（小さい波形）と全体のピークを作る。
 * @param clip 書き込む 1 件（samples は入っていること）
 */
void buildWave(VoiceClip& clip) {
    clip.wave.assign(kWaveBins, 0.0f);
    int peak = 0;
    const size_t count = clip.samples.size();
    for (size_t i = 0; i < count; ++i) {
        const int value = std::abs(static_cast<int>(clip.samples[i]));
        peak = std::max(peak, value);
        const size_t bin = std::min<size_t>(kWaveBins - 1, i * kWaveBins / std::max<size_t>(1, count));
        clip.wave[bin] = std::max(clip.wave[bin], value / 32768.0f);
    }
    clip.peakDb = peakToDb(peak / 32768.0f);
}

template <typename Consume>
void visitCaptureSamples(const spa_data& data, size_t count, Consume consume) {
    if (!count) return;
    constexpr size_t sampleBytes = sizeof(int16_t);
    const auto* bytes = static_cast<const uint8_t*>(data.data);
    const size_t offset = data.chunk->offset % data.maxsize;
    const size_t tail = data.maxsize - offset;
    const size_t first = std::min(count, tail / sampleBytes);
    consume(bytes + offset, first);
    if (first < count) {
        const size_t split = tail % sampleBytes;
        if (split != 0) {
            const uint8_t sample[] = {bytes[data.maxsize - 1], bytes[0]};
            consume(sample, 1);
        }
        consume(bytes + split, count - first - split);
    }
}

struct CaptureBlock {
    size_t end;
    size_t frames;
    double endTime;
};

template <size_t Capacity>
constexpr size_t captureStart(const std::array<CaptureBlock, Capacity>& blocks, size_t nextBlock,
                              size_t earliest, size_t end, double pressedAt) {
    size_t start = end;
    const size_t count = std::min(nextBlock, Capacity);
    for (size_t i = 1; i <= count; ++i) {
        const auto& block = blocks[(nextBlock - i) % Capacity];
        if (block.end <= earliest || pressedAt >= block.endTime) break;
        start = std::max(earliest, block.end - block.frames);
        const double framesAfterPress = (block.endTime - pressedAt) * kVoiceRate;
        if (framesAfterPress < static_cast<double>(block.end - start)) {
            start = block.end - static_cast<size_t>(framesAfterPress);
            break;
        }
    }
    return start;
}

constexpr std::array<CaptureBlock, 2> kCaptureBoundaryTest {{{1440, 480, 1.03}, {960, 480, 1.02}}};
// The press can fall before the most recent callback, before retained PCM, or after all captured PCM.
static_assert(captureStart(kCaptureBoundaryTest, 3, 480, 1440, 1.01501) == 721);
static_assert(captureStart(kCaptureBoundaryTest, 3, 600, 1440, 1.0) == 600);
static_assert(captureStart(kCaptureBoundaryTest, 3, 480, 1440, 1.04) == 1440);

}  // namespace

// The capture callback owns the timeline. The control thread can read published
// PCM for DSP calibration without locking or changing the recording boundary.
class VoiceCheck::CaptureHistory {
public:
    void append(pw_stream* stream, const spa_data& data, size_t frames, bool muted) {
        const double now = monotonicSeconds();
        double endTime = now;
        pw_time time {};
        if (pw_stream_get_time_n(stream, &time, sizeof(time)) >= 0 && time.rate.denom != 0) {
            const double graphTime = time.now * 1e-9;
            const double delay = (std::max<int64_t>(0, time.delay) + static_cast<double>(time.buffered)) *
                                 time.rate.num / time.rate.denom;
            if (graphTime <= now && now - graphTime < 0.5 && delay < 0.5) endTime = graphTime - delay;
        }
        size_t end = this->end();
        visitCaptureSamples(data, frames, [&](const uint8_t* input, size_t count) {
            for (size_t i = 0; i < count; ++i) {
                uint16_t sample = 0;
                if (!muted) std::memcpy(&sample, input + i * sizeof(sample), sizeof(sample));
                samples_[end++ % samples_.size()].store(sample | (static_cast<uint32_t>(muted) << 16),
                                                        std::memory_order_relaxed);
            }
        });
        if (nextBlock_) {
            const auto& previous = blocks_[(nextBlock_ - 1) % blocks_.size()];
            const double duration = static_cast<double>(frames) / kVoiceRate;
            const double expected = previous.endTime + duration;
            if (endTime < expected && expected - now < duration) endTime = expected;
        }
        blocks_[nextBlock_++ % blocks_.size()] = {end, frames, endTime};
        end_.store(end, std::memory_order_release);
    }

    size_t end() const { return end_.load(std::memory_order_acquire); }
    size_t oldest() const { const size_t current = end(); return current - std::min(current, samples_.size()); }

    uint32_t at(size_t frame) const { return samples_[frame % samples_.size()].load(std::memory_order_relaxed); }

    size_t startAt(double pressedAt) const {
        return captureStart(blocks_, nextBlock_, oldest(), end(), pressedAt);
    }

private:
    std::array<std::atomic<uint32_t>, kCaptureHistoryFrames> samples_ {};
    std::array<CaptureBlock, kCaptureHistoryFrames / 32> blocks_ {};
    std::atomic<size_t> end_ {0};
    size_t nextBlock_ = 0;
};

// Captured frames are published by the RT callback. The selected DSP runs on
// the control thread and replaces only the published prefix, removing its fixed
// latency. Close drains its tail so starting a recording never trims speech.
class VoiceCheck::EarlyRecording {
public:
    ~EarlyRecording() {
        if (instance_) processor_->destroy(instance_);
        if (library_) dlclose(library_);
    }

    bool prepare(const VoiceClip& clip) {
        const char* directory = std::getenv("LADSPA_PATH");
        const char* home = std::getenv("HOME");
        if ((!directory || !*directory) && (!home || !*home)) return false;
        const std::string plugins = directory && *directory ? directory : std::string(home) + "/.local/lib/frame-mic-tuner";
        const std::string path = plugins + "/" + kLiveNoisePlugin;
        library_ = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!library_) return false;
        const auto get = reinterpret_cast<GetRecordedNoiseProcessor>(dlsym(library_, kRecordedNoiseProcessor));
        if (!get) return false;
        processor_ = get();
        mode_ = clip.noiseMode;
        parameters_ = parameters(clip);
        instance_ = processor_->create(plugins.c_str(), static_cast<int>(mode_), kVoiceRate,
            parameters_[0], parameters_[1], parameters_[2], &latency_);
        return instance_ != nullptr;
    }

    bool matches(const VoiceClip& clip) const {
        return clip.noiseMode == mode_ && parameters(clip) == parameters_;
    }

    bool canWarmThrough(size_t end) const { return end >= warmed_; }

    bool warm(const CaptureHistory& history, size_t end) {
        if (!canWarmThrough(end)) return false;
        size_t start = std::max({warmed_, history.oldest(), end - std::min(end, voiceWarmFrames(mode_))});
        std::array<int16_t, 1024> input;
        while (start < end) {
            const size_t count = std::min(end - start, input.size());
            for (size_t i = 0; i < count; ++i)
                input[i] = static_cast<int16_t>(history.at(start + i));
            if (!processor_->process(instance_, input.data(), nullptr, count)) return false;
            start += count;
        }
        warmed_ = end;
        return true;
    }

    size_t renderedFrames() const { return processed_ - std::min<size_t>(processed_, latency_); }

    bool process(int16_t* samples, const uint8_t* muted, size_t frames, bool finish) {
        if (failed_) return false;
        std::array<int16_t, 1024> output;
        const auto write = [&](size_t count) {
            const size_t skip = processed_ < latency_ ? std::min<size_t>(count, latency_ - processed_) : 0;
            if (skip < count) std::copy_n(output.data() + skip, count - skip, samples + (processed_ + skip - latency_));
            processed_ += count;
        };
        while (processed_ < frames) {
            const size_t count = std::min(output.size(), frames - processed_);
            for (size_t i = processed_; i < processed_ + count; ++i) {
                if (muted[i]) samples[i] = 0;
            }
            if (!processor_->process(instance_, samples + processed_, output.data(), count)) {
                failed_ = true;
                return false;
            }
            write(count);
        }
        if (finish) {
            const size_t end = frames + latency_;
            while (processed_ < end) {
                const size_t count = std::min(output.size(), end - processed_);
                if (!processor_->process(instance_, nullptr, output.data(), count)) {
                    failed_ = true;
                    return false;
                }
                write(count);
            }
        }
        return true;
    }

private:
    static std::array<double, 3> parameters(const VoiceClip& clip) {
        return {clip.nsParamsKnown ? clip.nsVad : kNsVadDefault, clip.nsParamsKnown ? clip.nsGrace : kNsGraceDefault,
                clip.steadyDbKnown ? clip.steadyDb : kSteadyDbDefault};
    }

    void* library_ = nullptr;
    const RecordedNoiseProcessor* processor_ = nullptr;
    void* instance_ = nullptr;
    NoiseMode mode_ = NoiseMode::Off;
    std::array<double, 3> parameters_ {};
    unsigned latency_ = 0;
    size_t warmed_ = 0;
    size_t processed_ = 0;
    bool failed_ = false;
};

// Watch the live graph on the recording stream's control loop. Registry
// callbacks and snapshots share the thread-loop lock with stream teardown.
class VoiceCheck::RecordingNoiseRoute {
public:
    explicit RecordingNoiseRoute(const std::atomic<size_t>& frames, std::atomic<int>* tapMute = nullptr,
                                 std::vector<uint8_t>* muteMask = nullptr)
        : frames_(frames), tapMute_(tapMute), muteMask_(muteMask) {}

    ~RecordingNoiseRoute() {
        links_.clear();
        nodeProxies_.clear();
        releaseMetadata();
        if (registry_ != nullptr) {
            spa_hook_remove(&registryListener_);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        }
    }

    void attach(pw_stream* stream) {
        stream_ = stream;
        auto* core = pw_stream_get_core(stream);
        if (core == nullptr) return;
        registry_ = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
        if (registry_ == nullptr) return;
        static const pw_registry_events events = [] {
            pw_registry_events e {};
            e.version = PW_VERSION_REGISTRY_EVENTS;
            e.global = [](void* data, uint32_t id, uint32_t, const char* type, uint32_t version,
                          const spa_dict* props) {
                auto& self = *static_cast<RecordingNoiseRoute*>(data);
                if (!self.valid_) return;
                try {
                    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
                        self.addNode(id, version);
                    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
                        self.addLink(id, version);
                    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && props) {
                        const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
                        if (name && std::string_view(name) == "filters") self.bindMetadata(id, version);
                    }
                } catch (const std::bad_alloc&) {
                    self.valid_ = false;
                }
            };
            e.global_remove = [](void* data, uint32_t id) {
                auto& self = *static_cast<RecordingNoiseRoute*>(data);
                if (id == self.metadataId_) {
                    self.releaseMetadata();
                    self.liveRequest_ = {};
                    self.setLiveState({});
                }
                self.removeGlobal(id);
            };
            return e;
        }();
        if (pw_registry_add_listener(registry_, &registryListener_, &events, this) < 0) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
            registry_ = nullptr;
        }
    }

    void observeStart() noexcept {
        if (tapMute_ || !history_.first()) observeRecordedRoute();
    }

    void resetHistory() noexcept {
        history_ = {};
        verifiedRouteFrames_ = 0;
    }

    void beginMuteChecks(double pressedAt) {
        muteCheckedFrames_ = 0;
        muteChangeThrough_ = 0;
        muteCheckSeq_ = -1;
        muteChangedBeforeFirstBlock_ = lastMuteChange_ >= pressedAt;
    }

    void checkTapMute(size_t frames, pw_thread_loop* finishLoop = nullptr) {
        if (!muteNode_ || frames <= muteCheckedFrames_) return;
        const double now = monotonicSeconds();
        if (!finishLoop && ((muteCheckSeq_ >= 0 && now < muteCheckRetryAt_) ||
                            frames - muteCheckedFrames_ < kMuteCheckFrames)) return;
        muteCheckRetryAt_ = now + kMuteCheckTimeoutNs * 1e-9;
        if (muteChangedBeforeFirstBlock_) {
            muteChangeThrough_ = frames;
            muteChangedBeforeFirstBlock_ = false;
        }
        muteCheckThrough_ = frames;
        muteCheckSeq_ = pw_node_enum_params(muteNode_, 0, SPA_PARAM_Props, 0, 1, nullptr);
        if (!finishLoop || muteCheckSeq_ < 0) return;
        timespec deadline {};
        if (pw_thread_loop_get_time(finishLoop, &deadline, kMuteCheckTimeoutNs) < 0) return;
        muteCheckLoop_ = finishLoop;
        while (muteCheckSeq_ >= 0 && pw_thread_loop_timed_wait_full(finishLoop, &deadline) == 0) {}
        muteCheckLoop_ = nullptr;
    }

    size_t muteCheckedFrames() const { return muteCheckedFrames_; }
    size_t verifiedRouteFrames() const { return verifiedRouteFrames_; }
    std::optional<RecordingRoute> firstRoute() const { return history_.first(); }

    bool matches(NoiseMode mode) noexcept {
        const auto& route = currentRoute();
        return route && route->matchesRequestedNoise(mode, liveRequest_, liveState_);
    }

    std::optional<NoiseMode> recordableNoise(NoiseMode requested) noexcept {
        const auto& route = currentRoute();
        return route ? route->recordableNoise(requested, liveRequest_, liveState_) : std::nullopt;
    }

    const char* firstRouteLabel() const { return label(history_.first()); }

    std::optional<RecordingRoute> takeVerifiedRoute() noexcept {
        return valid_ ? history_.takeVerified() : std::nullopt;
    }

    const char* observeEnd() noexcept {
        const auto& route = currentRoute();
        remember(route);
        return label(route);
    }

private:
    void bindMetadata(uint32_t id, uint32_t version) {
        if (metadata_) return;
        metadata_ = static_cast<pw_metadata*>(pw_registry_bind(registry_, id, PW_TYPE_INTERFACE_Metadata,
            std::min(version, uint32_t{PW_VERSION_METADATA}), 0));
        if (!metadata_) return;
        metadataId_ = id;
        static const pw_metadata_events events = {
            PW_VERSION_METADATA_EVENTS,
            [](void* data, uint32_t subject, const char* key, const char*, const char* value) -> int {
                if (subject != PW_ID_CORE) return 0;
                auto& self = *static_cast<RecordingNoiseRoute*>(data);
                if (!key || std::string_view(key) == kLiveNoiseRequest)
                    self.liveRequest_ = key && value ? LiveNoiseRequest::parse(value) : LiveNoiseRequest{};
                if (!key || std::string_view(key) == kLiveNoiseState)
                    self.setLiveState(key && value ? LiveNoiseState::parse(value) : LiveNoiseState{});
                return 0;
            },
        };
        pw_metadata_add_listener(metadata_, &metadataListener_, &events, this);
    }

    void releaseMetadata() {
        if (!metadata_) return;
        spa_hook_remove(&metadataListener_);
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata_));
        metadata_ = nullptr;
        metadataId_ = PW_ID_ANY;
    }

    void setLiveState(LiveNoiseState state) noexcept {
        if (liveState_.active() == state.active()) {
            liveState_ = state;
            return;
        }
        observeStart();
        liveState_ = state;
        observeChange();
    }

    static const char* label(const std::optional<RecordingRoute>& route) {
        if (!route) return "unverified";
        return route->noiseMode ? noiseModeName(*route->noiseMode) : "bypass";
    }

    const std::optional<RecordingRoute>& currentRoute() noexcept {
        const uint32_t recorderId = pw_stream_get_node_id(stream_);
        if (routeCached_ && cachedRecorder_ == recorderId) return cachedRoute_;
        cachedRoute_.reset();
        cachedRecorder_ = recorderId;
        routeCached_ = true;
        if (!valid_ || recorderId == PW_ID_ANY) return cachedRoute_;
        try {
            std::vector<NoiseRouteLink> links;
            links.reserve(links_.size());
            for (const auto& [id, link] : links_) {
                if (link.input != PW_ID_ANY) {
                    links.push_back({std::to_string(link.output), std::to_string(link.input), link.active, false,
                                     link.outputPort, link.inputPort});
                }
            }
            cachedRoute_ = traceRecordingRoute(nodes_, links, std::to_string(recorderId), liveState_.active());
        } catch (const std::bad_alloc&) {
            cachedRoute_.reset();
        }
        return cachedRoute_;
    }

    void observeChange() noexcept {
        routeCached_ = false;
        observeRecordedRoute();
    }

    void observeRecordedRoute() noexcept {
        const auto count = frames_.load(std::memory_order_acquire);
        if (valid_ && history_.consistent() && count > 0) {
            remember(currentRoute());
            if (history_.consistent() && history_.first()) verifiedRouteFrames_ = count;
        }
    }

    void updateTapMute(int muted) {
        if (tapMute_->exchange(muted) != muted) {
            lastMuteChange_ = monotonicSeconds();
            muteChangeThrough_ = frames_.load(std::memory_order_acquire);
            muteChangedBeforeFirstBlock_ = muteChangeThrough_ == 0;
        }
    }

    void readTapMute(int seq, bool muted) {
        updateTapMute(muted);
        if (seq < 0 || seq != muteCheckSeq_) return;
        // Audio was queued upstream of the public mute. Only expose batches
        // checked after capture and silence a whole batch if its state changed.
        const size_t redactThrough = muted ? muteCheckThrough_ : std::min(muteCheckThrough_, muteChangeThrough_);
        if (redactThrough > muteCheckedFrames_)
            std::fill(muteMask_->begin() + muteCheckedFrames_, muteMask_->begin() + redactThrough, 1);
        muteCheckedFrames_ = muteCheckThrough_;
        muteCheckSeq_ = -1;
        if (muteCheckLoop_) pw_thread_loop_signal(muteCheckLoop_, false);
    }

    void remember(const std::optional<RecordingRoute>& route) noexcept {
        try {
            history_.observe(route);
        } catch (const std::bad_alloc&) {
            history_.observe(std::nullopt);
        }
    }

    struct Link {
        explicit Link(RecordingNoiseRoute& route) : route(route) {}

        RecordingNoiseRoute& route;
        pw_link* proxy = nullptr;
        spa_hook listener {};
        uint32_t output = PW_ID_ANY;
        uint32_t input = PW_ID_ANY;
        uint32_t outputPort = PW_ID_ANY;
        uint32_t inputPort = PW_ID_ANY;
        bool active = false;

        ~Link() {
            if (proxy == nullptr) return;
            spa_hook_remove(&listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
        }
    };

    struct Node {
        Node(RecordingNoiseRoute& route, uint32_t id) : route(route), key(std::to_string(id)) {}

        RecordingNoiseRoute& route;
        std::string key;
        pw_node* proxy = nullptr;
        spa_hook listener {};
        bool watchesMute = false;

        ~Node() {
            if (proxy == nullptr) return;
            spa_hook_remove(&listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
        }
    };

    void updateNode(const std::string& key, const pw_node_info& info) {
        if (!(info.change_mask & (PW_NODE_CHANGE_MASK_STATE | PW_NODE_CHANGE_MASK_PROPS |
                                  PW_NODE_CHANGE_MASK_INPUT_PORTS | PW_NODE_CHANGE_MASK_OUTPUT_PORTS))) return;
        const auto current = nodes_.find(key);
        NoiseRouteNode node = current == nodes_.end() ? NoiseRouteNode{} : current->second;
        if (info.change_mask & PW_NODE_CHANGE_MASK_INPUT_PORTS) node.stereoInput = info.n_input_ports == 2;
        if (info.change_mask & PW_NODE_CHANGE_MASK_OUTPUT_PORTS) node.stereoOutput = info.n_output_ports == 2;
        if (info.change_mask & PW_NODE_CHANGE_MASK_STATE) node.available = info.state != PW_NODE_STATE_ERROR;
        if ((info.change_mask & PW_NODE_CHANGE_MASK_PROPS) && info.props != nullptr) {
            const auto property = [&](const char* key) -> std::string_view {
                const char* value = spa_dict_lookup(info.props, key);
                return value != nullptr ? value : "";
            };
            node.name = property(PW_KEY_NODE_NAME);
            node.group = property(PW_KEY_NODE_LINK_GROUP);
            const auto mediaClass = property(PW_KEY_MEDIA_CLASS);
            node.audioSource = mediaClass == "Audio/Source";
            node.recorder = mediaClass == "Stream/Input/Audio" && property(PW_KEY_NODE_VIRTUAL) != "true";
        }
        if (node.name.empty()) return;
        if (current != nodes_.end()) {
            const auto& previous = current->second;
            if (node.name == previous.name && node.group == previous.group &&
                node.available == previous.available && node.audioSource == previous.audioSource &&
                node.recorder == previous.recorder && node.stereoInput == previous.stereoInput &&
                node.stereoOutput == previous.stereoOutput) return;
        }
        observeStart();
        nodes_.insert_or_assign(key, std::move(node));
        observeChange();
    }

    void addNode(uint32_t id, uint32_t version) {
        // Registry globals expose only selected properties. Read the full node info
        // to pair the source and capture sides of each filter and loopback.
        const auto [it, inserted] = nodeProxies_.try_emplace(id, *this, id);
        if (!inserted) return;
        auto& node = it->second;
        node.proxy = static_cast<pw_node*>(
            pw_registry_bind(registry_, id, PW_TYPE_INTERFACE_Node, std::min(version, uint32_t{PW_VERSION_NODE}), 0));
        if (node.proxy == nullptr) {
            nodeProxies_.erase(it);
            return;
        }
        static const pw_node_events events = [] {
            pw_node_events e {};
            e.version = PW_VERSION_NODE_EVENTS;
            e.info = [](void* data, const pw_node_info* info) {
                auto& node = *static_cast<Node*>(data);
                if (!node.route.valid_) return;
                if (node.route.tapMute_ && !node.watchesMute && info->props) {
                    const char* name = spa_dict_lookup(info->props, PW_KEY_NODE_NAME);
                    if (name && kFramePublicMic == name) {
                        uint32_t props[] = {SPA_PARAM_Props};
                        node.watchesMute = pw_node_subscribe_params(node.proxy, props, 1) >= 0;
                        if (node.watchesMute) node.route.muteNode_ = node.proxy;
                    }
                }
                try {
                    node.route.updateNode(node.key, *info);
                } catch (const std::bad_alloc&) {
                    node.route.valid_ = false;
                }
            };
            e.param = [](void* data, int seq, uint32_t param, uint32_t, uint32_t, const spa_pod* pod) {
                auto& node = *static_cast<Node*>(data);
                if (node.proxy != node.route.muteNode_ || param != SPA_PARAM_Props || !pod) return;
                bool muted = true;
                if (spa_pod_parse_object(pod, SPA_TYPE_OBJECT_Props, nullptr,
                                         SPA_PROP_mute, SPA_POD_Bool(&muted)) >= 0) {
                    node.route.readTapMute(seq, muted);
                }
            };
            return e;
        }();
        if (pw_node_add_listener(node.proxy, &node.listener, &events, &node) < 0) nodeProxies_.erase(it);
    }

    void removeGlobal(uint32_t id) noexcept {
        if (!valid_) return;
        try {
            const auto node = nodeProxies_.find(id);
            const auto link = links_.find(id);
            if (node == nodeProxies_.end() && link == links_.end()) return;
            observeStart();
            if (node != nodeProxies_.end()) {
                if (node->second.proxy == muteNode_ && muteNode_) {
                    muteNode_ = nullptr;
                    muteCheckSeq_ = -1;
                    updateTapMute(-1);
                    if (muteCheckLoop_) pw_thread_loop_signal(muteCheckLoop_, false);
                }
                nodes_.erase(node->second.key);
                nodeProxies_.erase(node);
            }
            if (link != links_.end()) links_.erase(link);
            observeChange();
        } catch (const std::bad_alloc&) {
            valid_ = false;
        }
    }

    void addLink(uint32_t id, uint32_t version) {
        const auto [it, inserted] = links_.try_emplace(id, *this);
        if (!inserted) return;
        auto& link = it->second;
        link.proxy = static_cast<pw_link*>(
            pw_registry_bind(registry_, id, PW_TYPE_INTERFACE_Link, std::min(version, uint32_t{PW_VERSION_LINK}), 0));
        if (link.proxy == nullptr) {
            links_.erase(it);
            return;
        }
        static const pw_link_events events = [] {
            pw_link_events e {};
            e.version = PW_VERSION_LINK_EVENTS;
            e.info = [](void* data, const pw_link_info* info) {
                auto& link = *static_cast<Link*>(data);
                const bool active = info->state == PW_LINK_STATE_ACTIVE;
                if (link.output == info->output_node_id && link.input == info->input_node_id &&
                    link.outputPort == info->output_port_id && link.inputPort == info->input_port_id && link.active == active)
                    return;
                link.route.observeStart();
                link.output = info->output_node_id;
                link.input = info->input_node_id;
                link.outputPort = info->output_port_id;
                link.inputPort = info->input_port_id;
                link.active = active;
                link.route.observeChange();
            };
            return e;
        }();
        if (pw_link_add_listener(link.proxy, &link.listener, &events, &link) < 0) links_.erase(it);
    }

    const std::atomic<size_t>& frames_;
    std::atomic<int>* tapMute_;
    std::vector<uint8_t>* muteMask_;
    pw_node* muteNode_ = nullptr;
    pw_thread_loop* muteCheckLoop_ = nullptr;
    int muteCheckSeq_ = -1;
    size_t muteCheckThrough_ = 0;
    size_t muteCheckedFrames_ = 0;
    size_t muteChangeThrough_ = 0;
    size_t verifiedRouteFrames_ = 0;
    double lastMuteChange_ = 0.0;
    double muteCheckRetryAt_ = 0.0;
    bool muteChangedBeforeFirstBlock_ = false;
    pw_stream* stream_ = nullptr;
    pw_registry* registry_ = nullptr;
    spa_hook registryListener_ {};
    pw_metadata* metadata_ = nullptr;
    uint32_t metadataId_ = PW_ID_ANY;
    spa_hook metadataListener_ {};
    LiveNoiseRequest liveRequest_;
    LiveNoiseState liveState_;
    NoiseRouteNodes nodes_;
    std::map<uint32_t, Node> nodeProxies_;
    std::map<uint32_t, Link> links_;
    RecordingRouteHistory history_;
    bool valid_ = true;
    bool routeCached_ = false;
    uint32_t cachedRecorder_ = PW_ID_ANY;
    std::optional<RecordingRoute> cachedRoute_;
};

float peakToDb(float peak) {
    if (peak <= 1e-6f) return -120.0f;
    // double の log10 で計算する。glibc 2.43 の見出しでは float の log10f が新しい版（GLIBC_2.43）につながり、
    // 安定版 SteamOS（glibc 2.39）で起動しなくなるため
    return static_cast<float>(20.0 * std::log10(static_cast<double>(peak)));
}

VoiceCheck::VoiceCheck() = default;

VoiceCheck::~VoiceCheck() {
    shutdown();
}

bool VoiceCheck::ensureLoop() {
    if (loop_ != nullptr) return true;
    initPipeWireOnce();
    loop_ = pw_thread_loop_new("frame-mic-tuner-audio", nullptr);
    if (loop_ == nullptr) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stage=create_loop errno=%d", errno);
        return false;
    }
    // SIGTERM・SIGINT・SIGUSR1 はメインスレッドで受けたいので、止めた状態でスレッドを作る（マスクは引き継がれる）
    sigset_t blocked;
    sigset_t previous;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGUSR1);
    const bool maskSaved = pthread_sigmask(SIG_BLOCK, &blocked, &previous) == 0;
    const int started = pw_thread_loop_start(loop_);
    if (maskSaved) pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    if (started != 0) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stage=start_loop code=%d", started);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
        return false;
    }
    return true;
}

void VoiceCheck::recordProcess(bool tap) {
    auto* stream = (tap ? tapStream_ : captureStream_).load(std::memory_order_acquire);
    if (!stream) return;
    pw_buffer* buffer = pw_stream_dequeue_buffer(stream);
    if (buffer == nullptr) return;
    if (buffer->buffer != nullptr && buffer->buffer->n_datas > 0 && buffer->buffer->datas != nullptr) {
        const spa_data& d = buffer->buffer->datas[0];
        if (d.data != nullptr && d.chunk != nullptr && d.maxsize > 0) {
            if (d.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) {
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            const auto framesInBuffer = std::min(d.chunk->size, d.maxsize) / sizeof(int16_t);
            if (framesInBuffer > 0)
                (tap ? tapBuffers_ : captureBuffers_).fetch_add(1, std::memory_order_relaxed);
            const uint64_t recording = recordingId_.load(std::memory_order_acquire);
            const bool captureTap = recordFromTap_.load(std::memory_order_acquire);
            const bool muted = tap && tapMute_.load(std::memory_order_acquire) != 0;
            auto* history = tap ? tapPreroll_.get() : captureHistory_.get();
            const bool keep = recording && tap == captureTap;
            if (history && framesInBuffer && (!keep || recordFrames_.load(std::memory_order_relaxed) == 0))
                history->append(stream, d, framesInBuffer, muted);
            if (!keep) {
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            bool alreadyWriting = false;
            if (!recordWriterActive_.compare_exchange_strong(alreadyWriting, true)) {
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            if (recordingId_.load() != recording) {
                recordWriterActive_.store(false, std::memory_order_release);
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            constexpr size_t sampleBytes = sizeof(int16_t);
            size_t frames = recordFrames_.load(std::memory_order_relaxed);
            const size_t before = frames;
            const size_t count = std::min(framesInBuffer, kRecordFrames - frames);
            int peak = 0;
            const auto consume = [&](const uint8_t* samples, size_t length) {
                for (size_t i = 0; i < length; ++i) {
                    int16_t sample;
                    std::memcpy(&sample, samples + i * sampleBytes, sampleBytes);
                    peak = std::max(peak, std::abs(static_cast<int>(sample)));
                }
                std::memcpy(recordBuffer_.data() + frames, samples, length * sampleBytes);
                frames += length;
            };
            if (history && frames == 0 && count > 0) {
                const auto start = history->startAt(recordPressedAt_.load(std::memory_order_relaxed));
                const auto end = std::min(history->end(), start + kRecordFrames);
                if (tap && start != end) tapWarmEnd_ = start;
                for (size_t i = start; i < end; ++i) {
                    const uint32_t entry = history->at(i);
                    const auto sample = static_cast<int16_t>(entry);
                    recordBuffer_[frames] = sample;
                    if (tap) tapMuteMask_[frames] = static_cast<uint8_t>(entry >> 16);
                    peak = std::max(peak, std::abs(static_cast<int>(sample)));
                    ++frames;
                }
            } else if (count > 0) {
                if (tap) std::fill_n(tapMuteMask_.data() + frames, count, muted);
                if (muted) {
                    std::fill_n(recordBuffer_.data() + frames, count, 0);
                    frames += count;
                } else {
                    visitCaptureSamples(d, count, consume);
                }
            }
            if (frames > before) {
                int previous = levelPeak_.load(std::memory_order_relaxed);
                // The only competing store clears the peak to zero.
                if (!tap && peak > previous &&
                    !levelPeak_.compare_exchange_strong(previous, peak, std::memory_order_relaxed)) {
                    levelPeak_.store(peak, std::memory_order_relaxed);
                }
                recordFrames_.store(frames, std::memory_order_release);
            }
            recordWriterActive_.store(false, std::memory_order_release);
        }
    }
    pw_stream_queue_buffer(stream, buffer);
}

const pw_stream_events& VoiceCheck::recordEvents(bool tap) {
    static const auto capture = [] {
        pw_stream_events e {};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = [](void* data, pw_stream_state previous, pw_stream_state state, const char* error) {
            if (!streamFailed(previous, state)) return;
            auto& failure = static_cast<VoiceCheck*>(data)->recordFailure_;
            if (failure.reason != nullptr) return;
            failure.reason = state == PW_STREAM_STATE_ERROR ? "stream_error" : "disconnected";
            if (error != nullptr) std::snprintf(failure.detail, sizeof(failure.detail), "%s", error);
        };
        e.process = [](void* data) { static_cast<VoiceCheck*>(data)->recordProcess(false); };
        return e;
    }();
    static const auto early = [] {
        auto e = capture;
        e.state_changed = nullptr;
        e.process = [](void* data) { static_cast<VoiceCheck*>(data)->recordProcess(true); };
        return e;
    }();
    return tap ? early : capture;
}

const pw_stream_events& VoiceCheck::playEvents() {
    static const pw_stream_events events = [] {
        pw_stream_events e {};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = [](void* data, pw_stream_state previous, pw_stream_state state, const char* error) {
            if (!streamFailed(previous, state)) return;
            auto& failure = static_cast<VoiceCheck*>(data)->playFailure_;
            if (failure.reason != nullptr) return;
            failure.reason = state == PW_STREAM_STATE_ERROR ? "stream_error" : "disconnected";
            if (error != nullptr) std::snprintf(failure.detail, sizeof(failure.detail), "%s", error);
        };
        e.process = [](void* data) {
            auto* self = static_cast<VoiceCheck*>(data);
            auto* stream = self->playStream_.load(std::memory_order_acquire);
            if (stream == nullptr) return;
            pw_buffer* buffer = pw_stream_dequeue_buffer(stream);
            if (buffer == nullptr) return;
            if (buffer->buffer == nullptr || buffer->buffer->n_datas == 0 || buffer->buffer->datas == nullptr) {
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            spa_data& d = buffer->buffer->datas[0];
            if (d.chunk == nullptr) {
                pw_stream_queue_buffer(stream, buffer);
                return;
            }
            const auto& samples = self->playClip_->samples;
            const size_t position = self->playPos_.load(std::memory_order_relaxed);
            uint64_t frames = d.data != nullptr ? d.maxsize / sizeof(int16_t) : 0;
            if (buffer->requested > 0) frames = std::min(frames, buffer->requested);
            const size_t count = std::min<size_t>(samples.size() - position, frames);
            if (count > 0) std::memcpy(d.data, samples.data() + position, count * sizeof(int16_t));
            d.chunk->offset = 0;
            d.chunk->stride = sizeof(int16_t);
            d.chunk->size = static_cast<uint32_t>(count * sizeof(int16_t));
            buffer->size = count;
            pw_stream_queue_buffer(stream, buffer);
            if (count > 0) {
                if (position + count == samples.size()) pw_stream_flush(stream, true);
                self->playPos_.store(position + count, std::memory_order_relaxed);
            }
        };
        e.drained = [](void* data) { static_cast<VoiceCheck*>(data)->playDrained_ = true; };
        return e;
    }();
    return events;
}

pw_stream* VoiceCheck::connectStream(const char* name, bool capture, bool standby, bool tap) {
    pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY,
                                             capture ? "Capture" : "Playback", PW_KEY_NODE_NAME, name,
                                             PW_KEY_NODE_DESCRIPTION, "Frame Mic Tuner", PW_KEY_APP_NAME,
                                             "Frame Mic Tuner", "state.restore-props", "false",
                                             "state.restore-target", "false", nullptr);
    if (props == nullptr) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=%s stage=properties errno=%d", name, errno);
        return nullptr;
    }
    // A recording can be prepared before activation. Match it to the input
    // that was ready when it was prepared; playback still uses the default.
    if (capture) {
        const auto& target = tap ? tapSource_ : standbySourceName_;
        if (pw_properties_set(props, "frame-mic.voice-standby", standby ? "true" : "false") < 0 ||
            (tap && pw_properties_set(props, "frame-mic.voice-tap", "true") < 0) ||
            (!target.empty() &&
             (pw_properties_set(props, PW_KEY_TARGET_OBJECT, target.c_str()) < 0 ||
              pw_properties_set(props, "node.dont-move", "true") < 0 ||
              pw_properties_set(props, "node.dont-fallback", "true") < 0))) {
            pw_properties_free(props);
            return nullptr;
        }
    }
    pw_stream* stream = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), name, props,
                                             capture ? &recordEvents(tap) : &playEvents(), this);
    if (stream == nullptr) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=%s stage=create_stream errno=%d", name, errno);
        return nullptr;
    }

    uint8_t podBuffer[1024];
    spa_pod_builder builder;
    spa_pod_builder_init(&builder, podBuffer, sizeof(podBuffer));
    spa_audio_info_raw info {};
    info.format = SPA_AUDIO_FORMAT_S16;
    info.rate = kVoiceRate;
    info.channels = 1;
    info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    const spa_pod* params[1] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    constexpr auto flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                           PW_STREAM_FLAG_INACTIVE | PW_STREAM_FLAG_RT_PROCESS;
    const int result =
        pw_stream_connect(stream, capture ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          static_cast<pw_stream_flags>(flags), params, 1);
    if (result < 0) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=%s stage=connect code=%d detail=%s",
                      name, result, std::strerror(-result));
        pw_stream_destroy(stream);
        return nullptr;
    }
    return stream;
}

pw_stream* VoiceCheck::connectRecording(bool standby) {
    auto* stream = connectStream("frame-mic-tuner-record", true, standby);
    if (stream) {
        captureStream_.store(stream, std::memory_order_release);
        recordRoute_.reset(new (std::nothrow) RecordingNoiseRoute(recordFrames_));
        if (recordRoute_) recordRoute_->attach(stream);
    }
    return stream;
}

bool VoiceCheck::prepareRecording(const MicState& settings, std::optional<NoiseMode> requested, bool prepareEarly,
                                  const OutputProfile* profile, double pressedAt) {
    if (!settings.loaded) return false;
    if (recording()) return true;
    const double now = nowSeconds();
    const auto& source = settings.devices.defaultSourceName;
    if (source.empty()) return false;
    const bool sourceChanged = standbySourceName_ != source;
    const auto& input = settings.devices.defaultInputKey;
    const bool onDemand = !isBuiltinMic(input.empty() ? source : input);
    const bool policyChanged = sourceChanged || captureOnDemand_ != onDemand;
    if (onDemand && !policyChanged && loop_ && recordBuffer_.size() == kRecordFrames) return settings.readyForVoiceCheck();
    if (!loop_ && !policyChanged && now < nextRecordPrepare_) return false;
    if (!ensureLoop()) {
        nextRecordPrepare_ = now + 1.0;
        return false;
    }
    try {
        recordBuffer_.resize(kRecordFrames);
        if (sourceChanged) standbySourceName_ = source;
    } catch (const std::bad_alloc&) {
        nextRecordPrepare_ = now + 1.0;
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=record stage=allocate");
        return false;
    }

    pw_thread_loop_lock(loop_);
    const std::string noTarget;
    // SteamOS owns the RNN instance. Its processed stream is the only valid recording source.
    const bool allowTap = requested && *requested != NoiseMode::Valve;
    updateRecordingTap(allowTap && prepareEarly && !onDemand ? settings.voiceTapSource : noTarget, now);
    if (policyChanged) destroyStandbyRecording();
    captureOnDemand_ = onDemand;
    // Even a connected, inactive stream can trigger a Bluetooth profile change.
    if (onDemand) {
        pw_thread_loop_unlock(loop_);
        return settings.readyForVoiceCheck();
    }
    if (captureStream_ == nullptr && (policyChanged || now >= nextRecordPrepare_)) {
        nextRecordPrepare_ = now + 1.0;
        lastCaptureBuffers_ = 0;
        captureBuffers_.store(0, std::memory_order_relaxed);
        captureProgressAt_ = 0.0;
        captureHistory_.reset(new (std::nothrow) CaptureHistory);
        auto* stream = captureHistory_ ? connectRecording(true) : nullptr;
        if (stream && pw_stream_set_active(stream, true) < 0) destroyStandbyRecording();
    }
    // Keep the tap processor for a pending press that predates the shared DSP match.
    const auto ready = captureReady(requested.value_or(settings.noiseMode()), now, pressedAt);
    const bool sharedReady = ready && settings.readyForVoiceCheck();
    const bool early = allowTap && !sharedReady && tapReady(settings.voiceTapSource, now);
    const auto historyEnd = tapPreroll_ ? tapPreroll_->end() : 0;
    const bool prepareCandidate = allowTap && !sharedReady && tapPreroll_ && tapSource_ == settings.voiceTapSource;
    if (ready) nextRecordPrepare_ = now + 1.0;
    if (auto* stream = captureStream_.load(std::memory_order_relaxed)) {
        const auto state = pw_stream_get_state(stream, nullptr);
        if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED ||
            (!ready && now >= std::max(nextRecordPrepare_, captureProgressAt_) + kNoProgressSec)) {
            destroyStandbyRecording();
            nextRecordPrepare_ = now + 1.0;
        }
    }
    pw_thread_loop_unlock(loop_);
    if (prepareCandidate && *requested != NoiseMode::Off) {
        if (earlyPrepareMode_ != requested) {
            earlyPrepareMode_ = requested;
            nextEarlyPrepare_ = 0.0;
        }
        VoiceClip clip;
        setRecordingNoise(clip, settings, *requested, profile);
        if (now >= nextEarlyPrepare_) {
            const double waiting = pressedAt > 0.0
                ? std::clamp(monotonicSeconds() - pressedAt, 0.0, kVoiceRecordRequestSec) : 0.0;
            const size_t rewind = kRecordRewindFrames + static_cast<size_t>(waiting * kVoiceRate);
            const auto warmEnd = historyEnd - std::min(historyEnd, rewind);
            if (!prepareEarlyCapture(clip, warmEnd)) nextEarlyPrepare_ = now + 1.0;
        }
        return early && earlyRecording_ && earlyRecording_->matches(clip);
    }
    // A queued input event can predate the match we just observed. Retain its warmed DSP
    // through the same rewind window used by the tap history.
    const double rewindSeconds = static_cast<double>(kRecordRewindFrames) / kVoiceRate;
    if (sharedReady && earlyRecording_ && earlyPrepareMode_ == requested &&
        monotonicSeconds() - captureMatchAt_ < rewindSeconds) return true;
    earlyRecording_.reset();
    earlyPrepareMode_.reset();
    nextEarlyPrepare_ = 0.0;
    return sharedReady || early;
}

void VoiceCheck::updateRecordingTap(const std::string& target, double now) {
    if (target != tapSource_) {
        destroyRecordingTap();
        try {
            tapSource_ = target;
        } catch (const std::bad_alloc&) {
            return;
        }
        tapRetryAt_ = 0.0;
    }
    if (target.empty()) {
        if (!tapMuteMask_.empty()) std::vector<uint8_t>().swap(tapMuteMask_);
        return;
    }
    if (auto* stream = tapStream_.load(std::memory_order_relaxed)) {
        const auto state = pw_stream_get_state(stream, nullptr);
        const auto buffers = tapBuffers_.load(std::memory_order_relaxed);
        if (state == PW_STREAM_STATE_STREAMING && buffers != lastTapBuffers_) {
            lastTapBuffers_ = buffers;
            tapProgressAt_ = now;
        }
        if (!streamFailed(PW_STREAM_STATE_STREAMING, state) &&
            now - std::max(tapRetryAt_, tapProgressAt_) < kNoProgressSec) return;
        destroyRecordingTap();
    }
    if (now < tapRetryAt_) return;
    tapRetryAt_ = now + 1.0;
    tapPreroll_.reset(new (std::nothrow) CaptureHistory);
    if (!tapPreroll_) return;
    try {
        tapMuteMask_.resize(kRecordFrames);
    } catch (const std::bad_alloc&) {
        destroyRecordingTap();
        return;
    }
    auto* stream = connectStream("frame-mic-tuner-record-tap", true, true, true);
    if (!stream) return;
    tapStream_.store(stream, std::memory_order_release);
    tapRoute_.reset(new (std::nothrow) RecordingNoiseRoute(recordFrames_, &tapMute_, &tapMuteMask_));
    if (!tapRoute_) {
        destroyRecordingTap();
        return;
    }
    tapRoute_->attach(stream);
    if (pw_stream_set_active(stream, true) < 0) destroyRecordingTap();
}

void VoiceCheck::destroyRecordingTap() {
    if (auto* stream = tapStream_.exchange(nullptr)) {
        tapRoute_.reset();
        pw_stream_destroy(stream);
    }
    tapBuffers_.store(0, std::memory_order_relaxed);
    tapPreroll_.reset();
    earlyRecording_.reset();
    nextEarlyPrepare_ = 0.0;
    tapMute_.store(-1, std::memory_order_release);
    lastTapBuffers_ = 0;
    tapProgressAt_ = 0.0;
}

std::optional<NoiseMode> VoiceCheck::captureReady(NoiseMode mode, double now, double pressedAt) {
    auto* stream = captureStream_.load(std::memory_order_relaxed);
    if (!stream || recordWriterActive_.load()) return std::nullopt;
    const auto state = pw_stream_get_state(stream, nullptr);
    const unsigned buffers = captureBuffers_.load(std::memory_order_relaxed);
    if (buffers != lastCaptureBuffers_) {
        lastCaptureBuffers_ = buffers;
        captureProgressAt_ = now;
    }
    const auto actual = state == PW_STREAM_STATE_STREAMING && captureProgressAt_ > 0 &&
                        now - captureProgressAt_ < kNoProgressSec && recordRoute_
        ? recordRoute_->recordableNoise(mode) : std::nullopt;
    if (!actual) {
        captureMatchingMode_.reset();
        return std::nullopt;
    }
    if (captureMatchingMode_ != actual) {
        captureMatchingMode_ = actual;
        captureMatchBuffers_ = buffers;
        captureMatchAt_ = monotonicSeconds();
    }
    if (buffers == captureMatchBuffers_ ||
        !sharedCaptureCoversPress(captureMatchAt_, pressedAt, *actual != mode || mode == NoiseMode::Valve))
        return std::nullopt;
    return actual;
}

bool VoiceCheck::tapReady(const std::string& target, double now) {
    auto* tap = tapStream_.load(std::memory_order_relaxed);
    return tap && !recordWriterActive_.load() && tapMute_.load(std::memory_order_acquire) >= 0 &&
           !target.empty() && tapSource_ == target && pw_stream_get_state(tap, nullptr) == PW_STREAM_STATE_STREAMING &&
           tapProgressAt_ > 0 && now - tapProgressAt_ < kNoProgressSec && tapRoute_ && tapRoute_->matches(NoiseMode::Off);
}

void VoiceCheck::destroyStandbyRecording() {
    captureMatchingMode_.reset();
    if (auto* stream = captureStream_.exchange(nullptr)) {
        recordRoute_.reset();
        pw_stream_destroy(stream);
    }
    captureHistory_.reset();
}

void VoiceCheck::cancelPreparation() {
    if (recording() || (!captureStream_ && !tapStream_)) return;
    pw_thread_loop_lock(loop_);
    destroyStandbyRecording();
    destroyRecordingTap();
    pw_thread_loop_unlock(loop_);
    nextRecordPrepare_ = 0.0;
}

bool VoiceCheck::startRecording(const MicState& settings, bool quickMode, const std::function<bool()>& canRecord,
                                std::optional<NoiseMode> requested, const OutputProfile* profile, double pressedAt) {
    exportedDirectory_.clear();
    const auto hidden = [&] { return canRecord && !canRecord(); };
    if (hidden() || !settings.loaded) return false;
    if (recording()) return true;
    if (!loop_ || standbySourceName_ != settings.devices.defaultSourceName) return false;
    if (pressedAt <= 0.0) pressedAt = monotonicSeconds();
    finishPlayback("record_requested", false);  // スピーカーから出した音を録らないように
    VoiceClip pending;
    pending.recordedAt = std::time(nullptr);
    pending.quickMode = quickMode;
    setRecordingNoise(pending, settings, requested.value_or(settings.noiseMode()));
    // 音の出口とマイク（履歴に「AB13X・エコー除去オフ」「AB13X のマイク（処理なし）」などと出す）
    const AudioDevices& devices = settings.devices;
    const AudioEndpoint* output = devices.findOutput(devices.defaultOutputKey);
    const AudioEndpoint* input = devices.findInput(devices.defaultInputKey);
    pending.outputKnown = !devices.defaultOutputKey.empty();
    pending.outputSpeaker = isBuiltinSpeaker(devices.defaultOutputKey);
    pending.inputKnown = !devices.defaultInputKey.empty();
    pending.externalMic = pending.inputKnown && !isBuiltinMic(devices.defaultInputKey);
    if (pending.inputKnown && !pending.externalMic && (settings.noiseSelection > 0 || settings.nsKnown))
        pending.selectedNoiseMode = pending.noiseMode;
    std::string sourceName;
    try {
        pending.outputName = output != nullptr ? output->name : devices.defaultOutputKey;
        pending.micName = input != nullptr ? input->name : devices.defaultInputKey;
        sourceName = devices.defaultSourceName;
    } catch (const std::bad_alloc&) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=record stage=allocate");
        error_ = VoiceError::Record;
        return false;
    }
    pending_ = std::move(pending);
    recordSourceName_ = std::move(sourceName);
    lastRecordFrames_ = 0;
    recordProgressAt_ = nowSeconds();
    recordDeadline_ = recordProgressAt_ + kVoiceMaxSec + kNoProgressSec;
    levelPeak_ = 0;
    tapMeteredFrames_ = 0;

    // The first callback takes the recording boundary from the prepared stream
    // history, including audio that arrived while the click was being handled.
    pw_thread_loop_lock(loop_);
    const bool cancelled = hidden();
    int activationResult = 0;
    auto* stream = captureStream_.load(std::memory_order_relaxed);
    if (!cancelled && captureOnDemand_ && settings.readyForVoiceCheck() && !stream && !recordWriterActive_.load())
        stream = connectRecording(false);
    const auto actual = !captureOnDemand_ && settings.readyForVoiceCheck()
        ? captureReady(pending_.noiseMode, recordProgressAt_, pressedAt) : std::nullopt;
    const bool fallback = actual && actual != pending_.noiseMode;
    const bool sharedReady = settings.readyForVoiceCheck() &&
        (captureOnDemand_ ? stream != nullptr && !recordWriterActive_.load() : actual.has_value());
    bool early = false;
    if (!cancelled && !sharedReady && !captureOnDemand_ && requested && *requested != NoiseMode::Valve &&
        tapReady(settings.voiceTapSource, recordProgressAt_)) {
        setRecordingNoise(pending_, settings, *requested, profile);
        early = *requested == NoiseMode::Off || (earlyRecording_ && earlyRecording_->matches(pending_));
    }
    if (fallback) setRecordingNoise(pending_, settings, *actual);
    // Never rewind across a source handoff into samples from the previous denoiser.
    if (fallback || actual == NoiseMode::Valve) pressedAt = std::max(pressedAt, captureMatchAt_);
    if (!cancelled && sharedReady && !captureOnDemand_) {
        const spa_dict_item props[] = {{"frame-mic.voice-standby", "false"}};
        const spa_dict dict = SPA_DICT_INIT_ARRAY(props);
        activationResult = pw_stream_update_properties(stream, &dict);
    }
    if (!cancelled && (sharedReady || early) && activationResult >= 0) {
        recordFailure_ = {};
        recordFrames_.store(0, std::memory_order_relaxed);
        auto* route = early ? tapRoute_.get() : recordRoute_.get();
        if (route) route->resetHistory();
        if (early) tapRoute_->beginMuteChecks(pressedAt);
        recordPressedAt_.store(pressedAt, std::memory_order_relaxed);
        recordFromTap_.store(early, std::memory_order_release);
        pending_.id = nextId_++;
        recordingId_.store(pending_.id, std::memory_order_release);
        if (captureOnDemand_ && (activationResult = pw_stream_set_active(stream, true)) < 0) {
            recordingId_.store(0);
            destroyStandbyRecording();
        }
    }
    pw_thread_loop_unlock(loop_);
    if (activationResult < 0) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=record stage=activate code=%d detail=%s",
                      activationResult, std::strerror(-activationResult));
    }
    if (!recording()) {
        std::string().swap(recordSourceName_);
        pending_ = {};
        if (cancelled) shutdown();
        else if (activationResult < 0) error_ = VoiceError::Record;
        return false;
    }
    error_ = VoiceError::None;
    const bool noisePrepared = !early || pending_.noiseMode == NoiseMode::Off ||
                               (earlyRecording_ && earlyRecording_->matches(pending_));
    diagnosticLog(LOG_NOTICE, "event=voice.record_started clip=%llu input=%s selected_noise=%s path=%s noise_prepared=%d",
                  static_cast<unsigned long long>(pending_.id),
                  !pending_.inputKnown ? "unknown" : pending_.externalMic ? "external" : "built_in",
                  noiseModeName(pending_.noiseMode), early ? "pre_noise_tap" : "shared", noisePrepared);
    return true;
}

void VoiceCheck::stopRecording() {
    finishRecording("user_stop", false);
}

bool VoiceCheck::prepareEarlyCapture(const VoiceClip& clip, size_t historyEnd) {
    if (!tapPreroll_) return false;
    try {
        if (!earlyRecording_ || !earlyRecording_->matches(clip) || !earlyRecording_->canWarmThrough(historyEnd)) {
            earlyRecording_.reset();
            auto candidate = std::make_unique<EarlyRecording>();
            if (!candidate->prepare(clip)) return false;
            earlyRecording_ = std::move(candidate);
        }
        if (earlyRecording_->warm(*tapPreroll_, historyEnd)) return true;
        earlyRecording_.reset();
        return false;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool VoiceCheck::processEarlyCapture(size_t frames, bool finish) {
    if (!frames || pending_.noiseMode == NoiseMode::Off) return true;
    if (!earlyRecording_ || !earlyRecording_->matches(pending_) || !earlyRecording_->canWarmThrough(tapWarmEnd_)) {
        if (!finish && nowSeconds() < nextEarlyPrepare_) return true;
        if (!prepareEarlyCapture(pending_, tapWarmEnd_)) {
            nextEarlyPrepare_ = nowSeconds() + 1.0;
            return !finish;
        }
    }
    return earlyRecording_->warm(*tapPreroll_, tapWarmEnd_) &&
           earlyRecording_->process(recordBuffer_.data(), tapMuteMask_.data(), frames, finish);
}

void VoiceCheck::finishRecording(const char* reason, bool failed) {
    if (!recording()) return;
    pw_thread_loop_lock(loop_);
    const bool early = recordFromTap_.load(std::memory_order_relaxed);
    auto* stream = (early ? tapStream_ : captureStream_).load(std::memory_order_relaxed);
    recordingId_.store(0);
    recordFromTap_.store(false, std::memory_order_release);
    // Copy only the published prefix. A concurrent callback can still append
    // beyond that prefix, and its write position is kept until the next clip.
    size_t count = recordFrames_.load(std::memory_order_acquire);
    const uint32_t nodeId = stream ? pw_stream_get_node_id(stream) : PW_ID_ANY;
    const StreamFailure failure = early ? StreamFailure{} : recordFailure_;
    const char* startMode = "unverified";
    const char* endMode = "unverified";
    std::optional<RecordingRoute> verifiedRoute;
    auto* route = early ? tapRoute_.get() : recordRoute_.get();
    if (route && !failure.reason && count >= kMinClipFrames) {
        if (early) route->observeStart();
        endMode = route->observeEnd();
        startMode = route->firstRouteLabel();
        verifiedRoute = route->takeVerifiedRoute();
        if (early) {
            const size_t captured = count;
            if (!verifiedRoute) verifiedRoute = route->firstRoute();
            count = std::min(count, route->verifiedRouteFrames());
            route->checkTapMute(count, loop_);
            count = std::min(count, route->muteCheckedFrames());
            if (count < captured && !failed) {
                failed = true;
                reason = "early_capture_incomplete";
            }
        }
    }
    const spa_dict_item props[] = {{"frame-mic.voice-standby", "true"}};
    const spa_dict dict = SPA_DICT_INIT_ARRAY(props);
    if (!early && (captureOnDemand_ || failed || failure.reason || !stream || pw_stream_update_properties(stream, &dict) < 0)) {
        destroyStandbyRecording();
        nextRecordPrepare_ = 0.0;
    }
    pw_thread_loop_unlock(loop_);

    if (early && count >= kMinClipFrames) {
        if (!verifiedRoute || verifiedRoute->noiseMode != NoiseMode::Off) {
            count = 0;
            failed = true;
        } else if (!processEarlyCapture(count, true)) {
            count = std::min(count, earlyRecording_ ? earlyRecording_->renderedFrames() : 0);
            failed = true;
        }
    }
    earlyRecording_.reset();
    if (early && failed) {
        pw_thread_loop_lock(loop_);
        destroyRecordingTap();
        pw_thread_loop_unlock(loop_);
    }
    auto pending = std::exchange(pending_, {});
    const auto sourceName = std::exchange(recordSourceName_, {});
    if (early && count >= kMinClipFrames) {
        verifiedRoute->noiseMode = pending.noiseMode;
        startMode = endMode = noiseModeName(pending.noiseMode);
    }
    if (verifiedRoute && verifiedRoute->noiseMode) {
        const bool expectedBuiltin = pending.inputKnown && !pending.externalMic;
        pending.inputKnown = true;
        pending.externalMic = false;
        if (const auto echoMode = verifiedRoute->echoMode) {
            pending.echoKnown = true;
            pending.echo = *echoMode != RecordingEchoMode::Off;
            pending.gain = *echoMode == RecordingEchoMode::Valve;
        }
        const bool expectedNoise = expectedBuiltin && *verifiedRoute->noiseMode == pending.noiseMode;
        pending.nsParamsKnown &= expectedNoise;
        pending.steadyDbKnown &= expectedNoise;
        pending.noiseMode = *verifiedRoute->noiseMode;
        pending.noiseKnown = true;
    } else {
        const bool verifiedBypass = pending.externalMic && verifiedRoute &&
            !sourceName.empty() && sourceName == verifiedRoute->externalSource;
        pending.inputKnown = verifiedBypass;
        pending.externalMic = verifiedBypass;
        if (verifiedRoute) pending.selectedNoiseMode.reset();
    }
    if (failure.reason) reason = failure.reason;
    if (failed || failure.reason) {
        error_ = VoiceError::Record;
        diagnosticLog(LOG_WARNING, "event=voice.record_interrupted clip=%llu reason=%s detail=%s",
                      static_cast<unsigned long long>(pending.id), reason, failure.detail);
    }
    if (count < kMinClipFrames) {
        diagnosticLog(LOG_NOTICE, "event=voice.record_finished clip=%llu outcome=too_short reason=%s frames=%zu",
                      static_cast<unsigned long long>(pending.id), reason, count);
        return;
    }
    std::shared_ptr<VoiceClip> clip;
    try {
        clip = std::make_shared<VoiceClip>(std::move(pending));
        clip->samples.assign(recordBuffer_.begin(), recordBuffer_.begin() + count);
        if (early) {
            for (size_t i = 0; i < clip->samples.size(); ++i) {
                if (tapMuteMask_[i]) clip->samples[i] = 0;
            }
        }
        buildWave(*clip);
        clip->number = nextClipNumber_;
        clips_.push_front(clip);
        ++nextClipNumber_;
    } catch (const std::bad_alloc&) {
        diagnosticLog(LOG_WARNING, "event=voice.record_finished outcome=allocation_failed");
        error_ = VoiceError::Record;
        return;
    }
    diagnosticLog(LOG_NOTICE, "event=voice.record_finished clip=%llu node=%u outcome=retained reason=%s"
                  " frames=%zu peak_dbfs=%.1f noise_start=%s noise_end=%s noise_verified=%d",
                  static_cast<unsigned long long>(clip->id), nodeId, reason, count, clip->peakDb,
                  startMode, endMode, clip->noiseKnown || clip->externalMic);
    while (clips_.size() > kVoiceHistory) {
        if (playingId() == clips_.back()->id) stopPlayback();
        clips_.pop_back();  // いちばん古いものを消す（メモリから消えるだけ）
    }
}

bool VoiceCheck::play(uint64_t id) {
    exportedDirectory_.clear();
    finishRecording("playback_requested", false);
    finishPlayback("new_playback", false);
    std::shared_ptr<const VoiceClip> clip;
    for (const auto& c : clips_) {
        if (c->id == id) clip = c;
    }
    if (!clip) return false;
    if (!ensureLoop()) {
        error_ = VoiceError::Play;
        return false;
    }
    playClip_ = clip;
    playPos_ = 0;
    lastPlayPos_ = 0;
    playDrained_ = false;
    playFailure_ = {};
    playProgressAt_ = nowSeconds();
    playDeadline_ = playProgressAt_ + clip->seconds() + kNoProgressSec + kDrainTimeoutSec;
    pw_thread_loop_lock(loop_);
    playStream_ = connectStream("frame-mic-tuner-play", false);
    if (playStream_ != nullptr && pw_stream_set_active(playStream_, true) < 0) {
        pw_stream_destroy(playStream_.exchange(nullptr));
    }
    pw_thread_loop_unlock(loop_);
    if (playStream_ == nullptr) {
        playClip_.reset();
        error_ = VoiceError::Play;
        return false;
    }
    error_ = VoiceError::None;
    diagnosticLog(LOG_NOTICE, "event=voice.play_started clip=%llu frames=%zu",
                  static_cast<unsigned long long>(clip->id), clip->samples.size());
    return true;
}

void VoiceCheck::stopPlayback() {
    finishPlayback("user_stop", false);
}

void VoiceCheck::finishPlayback(const char* reason, bool failed) {
    if (playStream_ == nullptr) return;
    const auto clipId = static_cast<unsigned long long>(playingId());
    pw_thread_loop_lock(loop_);
    const StreamFailure failure = playDrained_ ? StreamFailure{} : playFailure_;
    pw_stream_destroy(playStream_.exchange(nullptr));
    const size_t frames = playPos_.load(std::memory_order_relaxed);
    pw_thread_loop_unlock(loop_);
    playClip_.reset();
    if (failure.reason) reason = failure.reason;
    const bool interrupted = failed || failure.reason;
    diagnosticLog(interrupted ? LOG_WARNING : LOG_NOTICE,
                  "event=voice.play_finished clip=%llu reason=%s frames=%zu detail=%s",
                  clipId, reason, frames, failure.detail);
}

void VoiceCheck::shutdown() {
    finishRecording("shutdown", false);
    finishPlayback("shutdown", false);
    if (loop_ != nullptr) {
        cancelPreparation();
        pw_thread_loop_stop(loop_);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
    nextRecordPrepare_ = 0.0;
    standbySourceName_.clear();
    tapSource_.clear();
    std::vector<uint8_t>().swap(tapMuteMask_);
    captureOnDemand_ = false;
    std::vector<int16_t>().swap(recordBuffer_);
}

bool VoiceCheck::update() {
    if (loop_ == nullptr) return false;
    bool full = false;
    const char* recordFailure = nullptr;
    bool playDone = false;
    const char* playFailure = nullptr;
    std::optional<size_t> earlyFrames;
    pw_thread_loop_lock(loop_);
    const double now = nowSeconds();
    if (recording()) {
        const bool early = recordFromTap_.load(std::memory_order_relaxed);
        const size_t frames = recordFrames_.load(std::memory_order_acquire);
        if (early && tapRoute_) {
            tapRoute_->checkTapMute(frames);
            earlyFrames = tapRoute_->muteCheckedFrames();
        }
        if (frames != lastRecordFrames_) {
            lastRecordFrames_ = frames;
            recordProgressAt_ = now;
        }
        full = frames == kRecordFrames;
        if (!full) {
            if (early) {
                auto* stream = tapStream_.load(std::memory_order_relaxed);
                if (!stream || streamFailed(PW_STREAM_STATE_STREAMING, pw_stream_get_state(stream, nullptr)))
                    recordFailure = "early_input_disconnected";
            } else {
                recordFailure = recordFailure_.reason;
            }
            if (!recordFailure && now - recordProgressAt_ >= kNoProgressSec)
                recordFailure = frames == 0
                    ? "no_initial_frames" : "no_frame_progress";
            if (!recordFailure && now >= recordDeadline_) recordFailure = "deadline";
        }
        auto* route = early ? tapRoute_.get() : recordRoute_.get();
        if (route && !full && !recordFailure) route->observeStart();
    }
    if (playStream_ != nullptr) {
        playDone = playDrained_;
        const size_t position = playPos_.load(std::memory_order_relaxed);
        if (position != lastPlayPos_) {
            lastPlayPos_ = position;
            playProgressAt_ = now;
        }
        const bool draining = position == playClip_->samples.size();
        const double timeout = draining ? kDrainTimeoutSec : kNoProgressSec;
        const bool stalled = now - playProgressAt_ >= timeout;
        if (!playDone) {
            playFailure = playFailure_.reason;
            if (!playFailure && stalled) playFailure = draining ? "drain_timeout" : "no_frame_progress";
            if (!playFailure && now >= playDeadline_) playFailure = "deadline";
        }
    }
    pw_thread_loop_unlock(loop_);

    bool changed = false;
    if (earlyFrames && *earlyFrames > tapMeteredFrames_) {
        int peak = 0;
        for (size_t frame = tapMeteredFrames_; frame < *earlyFrames; ++frame) {
            if (!tapMuteMask_[frame]) peak = std::max(peak, std::abs(static_cast<int>(recordBuffer_[frame])));
        }
        tapMeteredFrames_ = *earlyFrames;
        levelPeak_.store(std::max(peak, levelPeak_.load(std::memory_order_relaxed)), std::memory_order_relaxed);
    }
    if (earlyFrames && !full && !recordFailure && !processEarlyCapture(*earlyFrames, false)) {
        recordFailure = "early_noise_processing_failed";
    }
    if (full || recordFailure) {
        finishRecording(full ? "time_limit" : recordFailure, recordFailure != nullptr);
        if (recordFailure) error_ = VoiceError::Record;
        changed = true;
    }
    if (playDone || playFailure) {
        finishPlayback(playDone ? "drained" : playFailure, playFailure != nullptr);
        if (playFailure) error_ = VoiceError::Play;
        changed = true;
    }
    return changed;
}

void VoiceCheck::exportRecording(const VoiceClip& clip) {
    try {
        const auto path = exportVoiceWav(clip);
        diagnosticLog(LOG_NOTICE, "event=voice.exported clip=%llu file=%s",
                      static_cast<unsigned long long>(clip.id), path.filename().c_str());
        exportedDirectory_ = path.parent_path().string();
        error_ = VoiceError::None;
    } catch (const std::exception& error) {
        diagnosticLog(LOG_WARNING, "event=voice.export_failed clip=%llu detail=%s",
                      static_cast<unsigned long long>(clip.id), error.what());
        error_ = VoiceError::Export;
        exportedDirectory_.clear();
    }
}

void VoiceCheck::deleteRecording(uint64_t id) {
    const auto clip = std::find_if(clips_.begin(), clips_.end(), [id](const auto& item) { return item->id == id; });
    if (clip == clips_.end()) return;
    if (playingId() == id) finishPlayback("clip_deleted", false);
    clips_.erase(clip);
}

VoiceView VoiceCheck::view() {
    VoiceView view;
    view.clips.assign(clips_.begin(), clips_.end());
    view.error = error_;
    view.exportedDirectory = exportedDirectory_;
    if (loop_ == nullptr) return view;
    view.recording = recording();
    if (view.recording) {
        const size_t frames = recordFrames_.load(std::memory_order_relaxed);
        view.recordSec = static_cast<double>(frames) / kVoiceRate;
        view.levelDb = peakToDb(levelPeak_.exchange(0, std::memory_order_relaxed) / 32768.0f);
    }
    view.playing = playStream_ != nullptr;
    if (view.playing) {
        view.playingId = playClip_->id;
        view.playSec = static_cast<double>(playPos_.load(std::memory_order_relaxed)) / kVoiceRate;
    }
    return view;
}
