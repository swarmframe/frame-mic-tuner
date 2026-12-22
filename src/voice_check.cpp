// 声のチェックの実装。
#include "voice_check.h"
#include "diagnostics.h"
#include "noise_route.h"
#include "voice_export.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include <pthread.h>
#include <signal.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

namespace {

/** つないだ直後に捨てる長さ（秒）。tracker がフィルターを入れて、つなぎ方が落ち着くまで。 */
constexpr double kWarmupSec = 0.3;
/** これより短い録音は履歴に入れない（秒）。 */
constexpr double kMinClipSec = 0.2;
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

}  // namespace

// Watch the live graph on the recording stream's control loop. Registry
// callbacks and snapshots share the thread-loop lock with stream teardown.
class VoiceCheck::RecordingNoiseRoute {
public:
    ~RecordingNoiseRoute() {
        links_.clear();
        if (registry_ != nullptr) {
            spa_hook_remove(&registryListener_);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        }
    }

    void attach(pw_stream* stream) {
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
                    if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0 && props != nullptr) {
                        self.addNode(id, props);
                    } else if (std::strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
                        self.addLink(id, version);
                    }
                } catch (const std::bad_alloc&) {
                    self.valid_ = false;
                }
            };
            e.global_remove = [](void* data, uint32_t id) {
                auto& self = *static_cast<RecordingNoiseRoute*>(data);
                self.links_.erase(id);
                self.nodes_.erase(std::to_string(id));
            };
            return e;
        }();
        if (pw_registry_add_listener(registry_, &registryListener_, &events, this) < 0) {
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
            registry_ = nullptr;
        }
    }

    std::optional<NoiseMode> mode(uint32_t recorderId) const {
        if (!valid_ || recorderId == PW_ID_ANY) return std::nullopt;
        try {
            std::vector<NoiseRouteLink> links;
            links.reserve(links_.size());
            for (const auto& [id, link] : links_) {
                if (link.input != PW_ID_ANY) {
                    links.push_back({std::to_string(link.output), std::to_string(link.input), link.active});
                }
            }
            return traceRecordingNoise(nodes_, links, std::to_string(recorderId));
        } catch (const std::bad_alloc&) {
            return std::nullopt;
        }
    }

private:
    struct Link {
        pw_link* proxy = nullptr;
        spa_hook listener {};
        uint32_t output = PW_ID_ANY;
        uint32_t input = PW_ID_ANY;
        bool active = false;

        ~Link() {
            if (proxy == nullptr) return;
            spa_hook_remove(&listener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(proxy));
        }
    };

    void addNode(uint32_t id, const spa_dict* props) {
        const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name == nullptr) return;
        const char* group = spa_dict_lookup(props, "node.link-group");
        const char* mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        const char* virtualNode = spa_dict_lookup(props, PW_KEY_NODE_VIRTUAL);
        auto& node = nodes_[std::to_string(id)];
        node.name = name;
        node.group = group != nullptr ? group : "";
        node.recorder = mediaClass != nullptr && std::strcmp(mediaClass, "Stream/Input/Audio") == 0 &&
                        (virtualNode == nullptr || std::strcmp(virtualNode, "true") != 0);
    }

    void addLink(uint32_t id, uint32_t version) {
        const auto [it, inserted] = links_.try_emplace(id);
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
                link.output = info->output_node_id;
                link.input = info->input_node_id;
                link.active = info->state == PW_LINK_STATE_ACTIVE;
            };
            return e;
        }();
        if (pw_link_add_listener(link.proxy, &link.listener, &events, &link) < 0) links_.erase(it);
    }

    pw_registry* registry_ = nullptr;
    spa_hook registryListener_ {};
    NoiseRouteNodes nodes_;
    std::map<uint32_t, Link> links_;
    bool valid_ = true;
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
    pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    const int started = pw_thread_loop_start(loop_);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    if (started != 0) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stage=start_loop code=%d", started);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
        return false;
    }
    return true;
}

const pw_stream_events& VoiceCheck::recordEvents() {
    static const pw_stream_events events = [] {
        pw_stream_events e {};
        e.version = PW_VERSION_STREAM_EVENTS;
        e.state_changed = [](void* data, pw_stream_state previous, pw_stream_state state, const char* error) {
            if (!streamFailed(previous, state)) return;
            auto& failure = static_cast<VoiceCheck*>(data)->recordFailure_;
            if (failure.reason != nullptr) return;
            failure.reason = state == PW_STREAM_STATE_ERROR ? "stream_error" : "disconnected";
            if (error != nullptr) std::snprintf(failure.detail, sizeof(failure.detail), "%s", error);
        };
        e.process = [](void* data) {
            auto* self = static_cast<VoiceCheck*>(data);
            pw_buffer* buffer = pw_stream_dequeue_buffer(self->recordStream_);
            if (buffer == nullptr) return;
            if (buffer->buffer->n_datas > 0) {
                const spa_data& d = buffer->buffer->datas[0];
                if (d.data == nullptr || d.chunk == nullptr || d.maxsize == 0) {
                    pw_stream_queue_buffer(self->recordStream_, buffer);
                    return;
                }
                constexpr size_t kSampleBytes = sizeof(int16_t);
                const auto* bytes = static_cast<const uint8_t*>(d.data);
                const size_t offset = d.chunk->offset % d.maxsize;
                const size_t count = std::min(d.chunk->size, d.maxsize) / kSampleBytes;
                const auto consume = [self](const uint8_t* data, size_t samples) {
                    const size_t skip = std::min(samples, self->recordSkip_);
                    const size_t store = std::min(samples - skip, self->recordBuffer_.size() - self->recordCount_);
                    int peak = 0;
                    for (size_t i = 0; i < skip + store; ++i) {
                        int16_t sample;
                        std::memcpy(&sample, data + i * sizeof(sample), sizeof(sample));
                        peak = std::max(peak, std::abs(static_cast<int>(sample)));
                    }
                    self->levelPeak_ = std::max(self->levelPeak_, peak / 32768.0f);
                    self->recordSkip_ -= skip;
                    if (store > 0) {
                        std::memcpy(self->recordBuffer_.data() + self->recordCount_, data + skip * kSampleBytes,
                                    store * kSampleBytes);
                        self->recordCount_ += store;
                    }
                };
                if (count > 0) {
                    self->recordProgressAt_ = nowSeconds();
                    const size_t tail = d.maxsize - offset;
                    const size_t first = std::min(count, tail / kSampleBytes);
                    consume(bytes + offset, first);
                    if (first < count) {
                        // The buffer boundary can split an S16 sample.
                        const size_t split = tail % kSampleBytes;
                        if (split != 0) {
                            const uint8_t sample[] = {bytes[d.maxsize - 1], bytes[0]};
                            consume(sample, 1);
                        }
                        consume(bytes + split, count - first - split);
                    }
                }
            }
            pw_stream_queue_buffer(self->recordStream_, buffer);
        };
        return e;
    }();
    return events;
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
            pw_buffer* buffer = pw_stream_dequeue_buffer(self->playStream_);
            if (buffer == nullptr) return;
            if (buffer->buffer->n_datas == 0 || !self->playClip_) {
                pw_stream_queue_buffer(self->playStream_, buffer);
                return;
            }
            spa_data& d = buffer->buffer->datas[0];
            if (d.data == nullptr || d.chunk == nullptr) {
                pw_stream_queue_buffer(self->playStream_, buffer);
                return;
            }
            uint64_t frames = d.maxsize / sizeof(int16_t);
            if (buffer->requested > 0) frames = std::min<uint64_t>(frames, buffer->requested);
            const std::vector<int16_t>& samples = self->playClip_->samples;
            const size_t left = samples.size() - std::min(self->playPos_, samples.size());
            const size_t count = std::min<size_t>(left, frames);
            if (count > 0) {
                std::memcpy(d.data, samples.data() + self->playPos_, count * sizeof(int16_t));
                self->playProgressAt_ = nowSeconds();
            }
            self->playPos_ += count;
            d.chunk->offset = 0;
            d.chunk->stride = sizeof(int16_t);
            d.chunk->size = static_cast<uint32_t>(count * sizeof(int16_t));
            pw_stream_queue_buffer(self->playStream_, buffer);
            // 全部渡したら、出し切るのを待つ（出し切ると drained が来る）
            if (self->playPos_ >= samples.size() && !self->playFlushed_) {
                self->playFlushed_ = true;
                self->playFlushedAt_ = nowSeconds();
                pw_stream_flush(self->playStream_, true);
            }
        };
        e.drained = [](void* data) { static_cast<VoiceCheck*>(data)->playDrained_ = true; };
        return e;
    }();
    return events;
}

pw_stream* VoiceCheck::connectStream(const char* name, bool capture) {
    pw_properties* props = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY,
                                             capture ? "Capture" : "Playback", PW_KEY_NODE_NAME, name,
                                             PW_KEY_NODE_DESCRIPTION, "Frame Mic Tuner", PW_KEY_APP_NAME,
                                             "Frame Mic Tuner", "state.restore-props", "false",
                                             "state.restore-target", "false", nullptr);
    // node.virtual は付けない（録音は tracker にマイク使用中と数えてもらう）。target も付けない（既定の入力・出力）
    pw_stream* stream = pw_stream_new_simple(pw_thread_loop_get_loop(loop_), name, props,
                                             capture ? &recordEvents() : &playEvents(), this);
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
    auto flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS;
    if (capture) flags |= PW_STREAM_FLAG_INACTIVE;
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

bool VoiceCheck::startRecording(const MicState& settings, const std::function<bool()>& canRecord) {
    exported_ = false;
    const auto hidden = [&] { return canRecord && !canRecord(); };
    if (hidden()) return false;
    if (recordStream_ != nullptr) return true;
    finishPlayback("record_requested", false);  // スピーカーから出した音を録らないように
    if (!ensureLoop()) {
        error_ = VoiceError::Record;
        return false;
    }
    pending_ = VoiceClip();
    pending_.recordedAt = std::time(nullptr);
    pending_.echoKnown = settings.echoKnown;
    pending_.echo = settings.echo;
    // 自動音量調整なしの方は frame-mic-tuner-denoise.service のプロセスにある（そのプロセスが動いていなければ Valve のまま）
    pending_.gain = !(settings.gainKnown && !settings.gain && settings.echoKnown && settings.echo && settings.ownEchoKnown);
    pending_.noiseMode = settings.noiseMode();
    pending_.nsParamsKnown = settings.nsParams.vadKnown && settings.nsParams.graceKnown;
    pending_.nsVad = settings.nsParams.vad;
    pending_.nsGrace = settings.nsParams.grace;
    pending_.steadyDbKnown = settings.steadyParams.dbKnown;
    pending_.steadyDb = settings.steadyParams.db;
    // 音の出口とマイク（履歴に「AB13X・エコー除去オフ」「AB13X のマイク（処理なし）」などと出す）
    const AudioDevices& devices = settings.devices;
    const AudioEndpoint* output = devices.findOutput(devices.defaultOutputKey);
    const AudioEndpoint* input = devices.findInput(devices.defaultInputKey);
    pending_.outputKnown = !devices.defaultOutputKey.empty();
    pending_.outputSpeaker = isBuiltinSpeaker(devices.defaultOutputKey);
    pending_.outputName = output != nullptr ? output->name : devices.defaultOutputKey;
    pending_.inputKnown = !devices.defaultInputKey.empty();
    pending_.externalMic = pending_.inputKnown && !isBuiltinMic(devices.defaultInputKey);
    pending_.micName = input != nullptr ? input->name : devices.defaultInputKey;
    recordBuffer_.assign(static_cast<size_t>(kVoiceMaxSec * kVoiceRate), 0);
    recordCount_ = 0;
    recordSkip_ = static_cast<size_t>(kWarmupSec * kVoiceRate);
    recordFailure_ = {};
    recordNoiseChecked_ = false;
    recordStartMode_.reset();
    recordProgressAt_ = nowSeconds();
    recordDeadline_ = recordProgressAt_ + kWarmupSec + kVoiceMaxSec + kNoProgressSec;
    levelPeak_ = 0.0f;

    // Connect inactive. Recheck visibility around activation with the loop locked
    // so a cancelled start cannot reach the recording callback.
    pw_thread_loop_lock(loop_);
    bool cancelled = hidden();
    int activationResult = 0;
    if (!cancelled) {
        recordStream_ = connectStream("frame-mic-tuner-record", true);
        cancelled = hidden();
        if (recordStream_ != nullptr && !cancelled) {
            activationResult = pw_stream_set_active(recordStream_, true);
            cancelled = hidden();
        }
        if (recordStream_ != nullptr && (cancelled || activationResult < 0)) {
            pw_stream_destroy(recordStream_);
            recordStream_ = nullptr;
        }
    }
    if (recordStream_ != nullptr && !pending_.externalMic) {
        recordRoute_.reset(new (std::nothrow) RecordingNoiseRoute);
        if (recordRoute_) recordRoute_->attach(recordStream_);
    }
    pw_thread_loop_unlock(loop_);
    if (cancelled) {
        recordBuffer_.clear();
        shutdown();
        return false;
    }
    if (activationResult < 0) {
        diagnosticLog(LOG_WARNING, "event=voice.setup_failed stream=record stage=activate code=%d detail=%s",
                      activationResult, std::strerror(-activationResult));
    }
    if (recordStream_ == nullptr) {
        error_ = VoiceError::Record;
        return false;
    }
    pending_.id = nextId_++;
    error_ = VoiceError::None;
    diagnosticLog(LOG_NOTICE, "event=voice.record_started clip=%llu input=%s selected_noise=%s",
                  static_cast<unsigned long long>(pending_.id),
                  !pending_.inputKnown ? "unknown" : pending_.externalMic ? "external" : "built_in",
                  noiseModeName(pending_.noiseMode));
    return true;
}

void VoiceCheck::stopRecording() {
    finishRecording("user_stop", false);
}

void VoiceCheck::finishRecording(const char* reason, bool failed) {
    if (recordStream_ == nullptr) return;
    pw_thread_loop_lock(loop_);
    const size_t count = recordCount_;
    const uint32_t nodeId = pw_stream_get_node_id(recordStream_);
    const StreamFailure failure = recordFailure_;
    const auto endMode = recordRoute_ && !failure.reason && count >= static_cast<size_t>(kMinClipSec * kVoiceRate)
        ? recordRoute_->mode(nodeId) : std::nullopt;
    recordRoute_.reset();
    pw_stream_destroy(recordStream_);
    recordStream_ = nullptr;
    pw_thread_loop_unlock(loop_);
    if (endMode && (!recordNoiseChecked_ || endMode == recordStartMode_)) {
        pending_.steadyDbKnown = pending_.steadyDbKnown && *endMode == pending_.noiseMode;
        pending_.noiseMode = *endMode;
        pending_.noiseKnown = true;
    }
    if (failure.reason) reason = failure.reason;
    if (failed || failure.reason) {
        diagnosticLog(LOG_WARNING, "event=voice.record_interrupted clip=%llu reason=%s detail=%s",
                      static_cast<unsigned long long>(pending_.id), reason, failure.detail);
    }
    auto clip = std::make_shared<VoiceClip>(pending_);
    clip->samples.assign(recordBuffer_.begin(), recordBuffer_.begin() + static_cast<long>(count));
    recordBuffer_.clear();
    recordBuffer_.shrink_to_fit();
    if (clip->seconds() < kMinClipSec) {
        diagnosticLog(LOG_NOTICE, "event=voice.record_finished clip=%llu outcome=too_short reason=%s frames=%zu",
                      static_cast<unsigned long long>(clip->id), reason, count);
        return;
    }
    buildWave(*clip);
    diagnosticLog(LOG_NOTICE, "event=voice.record_finished clip=%llu node=%u outcome=retained reason=%s"
                  " frames=%zu peak_dbfs=%.1f noise_start=%s noise_end=%s",
                  static_cast<unsigned long long>(clip->id), nodeId, reason, count, clip->peakDb,
                  recordStartMode_ ? noiseModeName(*recordStartMode_) : "unverified",
                  endMode ? noiseModeName(*endMode) : "unverified");
    clips_.push_front(clip);
    while (clips_.size() > kVoiceHistory) {
        if (playingId() == clips_.back()->id) stopPlayback();
        clips_.pop_back();  // いちばん古いものを消す（メモリから消えるだけ）
    }
}

bool VoiceCheck::play(uint64_t id) {
    exported_ = false;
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
    playFlushed_ = false;
    playDrained_ = false;
    playFailure_ = {};
    playProgressAt_ = nowSeconds();
    playDeadline_ = playProgressAt_ + clip->seconds() + kNoProgressSec + kDrainTimeoutSec;
    pw_thread_loop_lock(loop_);
    playStream_ = connectStream("frame-mic-tuner-play", false);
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
    const size_t frames = playPos_;
    pw_stream_destroy(playStream_);
    playStream_ = nullptr;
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
        pw_thread_loop_stop(loop_);
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
}

bool VoiceCheck::update() {
    if (loop_ == nullptr) return false;
    bool full = false;
    const char* recordFailure = nullptr;
    bool playDone = false;
    const char* playFailure = nullptr;
    pw_thread_loop_lock(loop_);
    const double now = nowSeconds();
    if (recordStream_ != nullptr) {
        full = recordCount_ == recordBuffer_.size();
        if (!full) {
            recordFailure = recordFailure_.reason;
            if (!recordFailure && now - recordProgressAt_ >= kNoProgressSec)
                recordFailure = recordSkip_ == static_cast<size_t>(kWarmupSec * kVoiceRate)
                    ? "no_initial_frames" : "no_frame_progress";
            if (!recordFailure && now >= recordDeadline_) recordFailure = "deadline";
        }
        if (recordCount_ > 0 && !recordNoiseChecked_ && recordRoute_ && !full && !recordFailure) {
            recordNoiseChecked_ = true;
            recordStartMode_ = recordRoute_->mode(pw_stream_get_node_id(recordStream_));
        }
    }
    if (playStream_ != nullptr) {
        playDone = playDrained_;
        const bool stalled = playFlushed_ ? now - playFlushedAt_ >= kDrainTimeoutSec
                                          : now - playProgressAt_ >= kNoProgressSec;
        if (!playDone) {
            playFailure = playFailure_.reason;
            if (!playFailure && stalled) playFailure = playFlushed_ ? "drain_timeout" : "no_frame_progress";
            if (!playFailure && now >= playDeadline_) playFailure = "deadline";
        }
    }
    pw_thread_loop_unlock(loop_);

    bool changed = false;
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
        error_ = VoiceError::None;
        exported_ = true;
    } catch (const std::exception& error) {
        diagnosticLog(LOG_WARNING, "event=voice.export_failed clip=%llu detail=%s",
                      static_cast<unsigned long long>(clip.id), error.what());
        error_ = VoiceError::Export;
        exported_ = false;
    }
}

VoiceView VoiceCheck::view() {
    VoiceView view;
    view.clips.assign(clips_.begin(), clips_.end());
    view.error = error_;
    view.exported = exported_;
    if (loop_ == nullptr) return view;
    pw_thread_loop_lock(loop_);
    view.recording = recordStream_ != nullptr;
    view.recordSec = static_cast<double>(recordCount_) / kVoiceRate;
    view.levelDb = peakToDb(levelPeak_);
    levelPeak_ = 0.0f;
    view.playing = playStream_ != nullptr && playClip_ != nullptr;
    if (view.playing) {
        view.playingId = playClip_->id;
        view.playSec = static_cast<double>(std::min(playPos_, playClip_->samples.size())) / kVoiceRate;
    }
    pw_thread_loop_unlock(loop_);
    return view;
}
