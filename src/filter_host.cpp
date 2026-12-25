#include "live_noise.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>

#include <sys/prctl.h>
#include <sys/resource.h>
#include <sched.h>
#include <unistd.h>
#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace {

constexpr char kHealthKey[] = "frame-mic.capture-health";
constexpr char kWarmKey[] = "frame-mic.capture-warm";
constexpr char kProbeRetryKey[] = "frame-mic.capture-probe-retry";
constexpr char kEpochKey[] = "frame-mic.capture-epoch";
constexpr char kCaptureStatusKey[] = "frame-mic.capture-status";
constexpr char kLiveInPath[] = "frame-mic.live-noise-in-path";
constexpr char kGraphControlName[] = "noise_suppressor_mono:Graph tag";
constexpr char kCompatRequest[] = "frame-mic.compat-prepare";
constexpr char kCompatSupport[] = "frame-mic.compat-prepare-supported";
constexpr char kLivePrepareSupport[] = "frame-mic.live-prepare-supported";
constexpr char kCompatProbe[] = "frame-mic-tuner-compat-health";
constexpr char kFrameSource[] = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr unsigned kCheckMs = 100;
constexpr unsigned kStallChecks = 4;
constexpr unsigned kDspBypassChecks = 5000 / kCheckMs;
constexpr unsigned kDspRestartChecks = 6500 / kCheckMs;
// Allow the tracker to start a shadow probe and finish its 3 s preparation
// and 1 s handoff before taking the graph away. Keep a hard restart limit.
constexpr unsigned kDspRecoveryChecks = kDspBypassChecks + 5000 / kCheckMs;
constexpr unsigned kSampleRate = 48000;
using CaptureEpoch = std::array<char, 1024>;

struct CaptureHealth {
    pw_stream* stream = nullptr;
    std::atomic<unsigned> frames {0};
    std::atomic<pid_t> dataThread {0};
    unsigned lastFrames = 0;
    unsigned epochStartFrames = 0;
    unsigned stalled = 0;
    std::string_view health = "waiting";
    bool flowing = false;
    CaptureEpoch requestedEpoch {}, publishedEpoch {};

    void reset() {
        if (stream) pw_stream_destroy(stream);
        stream = nullptr;
        frames.store(0, std::memory_order_relaxed);
        dataThread.store(0, std::memory_order_relaxed);
        lastFrames = epochStartFrames = stalled = 0;
        health = "waiting";
        flowing = false;
        requestedEpoch = publishedEpoch = {};
    }

    void check(const CaptureEpoch& epoch, unsigned warmFrames = kSampleRate / 4) {
        const unsigned current = frames.load(std::memory_order_relaxed);
        const bool advanced = current != lastFrames;
        const bool epochChanged = epoch != requestedEpoch;
        requestedEpoch = epoch;
        if (epochChanged || !flowing) epochStartFrames = current;
        const char* next = "waiting";
        if (pw_stream_get_state(stream, nullptr) == PW_STREAM_STATE_STREAMING) {
            if (advanced) {
                stalled = 0;
                flowing = true;
            } else if (stalled < kStallChecks) {
                ++stalled;
            }
            next = stalled == kStallChecks ? "stalled" : flowing ? "flowing" : "checking";
        } else {
            stalled = 0;
            flowing = false;
        }
        lastFrames = current;
        CaptureEpoch confirmed {};
        if (std::string_view(next) == "flowing" && !epochChanged && requestedEpoch[0] != '\0') {
            if (current - epochStartFrames >= warmFrames) confirmed = requestedEpoch;
        } else if (std::string_view(next) == "stalled") {
            epochStartFrames = current;
        }
        if (next == health && confirmed == publishedEpoch) return;
        const spa_dict_item props[] = {{kHealthKey, next}, {kEpochKey, confirmed.data()}};
        const spa_dict dict = SPA_DICT_INIT_ARRAY(props);
        if (pw_stream_update_properties(stream, &dict) >= 0) {
            health = next;
            publishedEpoch = confirmed;
        }
    }
};

static_assert(std::atomic<unsigned>::is_always_lock_free);
static_assert(std::atomic<pid_t>::is_always_lock_free);

pw_stream* connectHealthProbe(pw_core* core, CaptureHealth& health, spa_hook& listener, bool warm,
                              const char* target = kFrameSource, const char* name = "frame-mic-tuner-capture-health") {
    auto* props = pw_properties_new(PW_KEY_NODE_NAME, name,
                                    PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                    PW_KEY_NODE_VIRTUAL, "true", PW_KEY_NODE_PASSIVE, warm ? "false" : "true",
                                    kWarmKey, warm ? "true" : "false",
                                    PW_KEY_TARGET_OBJECT, target, "node.dont-move", "true",
                                    "node.dont-fallback", "true", "state.restore-props", "false",
                                    "state.restore-target", "false", kHealthKey, "waiting", nullptr);
    if (!props) return nullptr;
    health.stream = pw_stream_new(core, "Frame Mic Tuner capture health", props);
    if (!health.stream) return nullptr;

    static const pw_stream_events events = [] {
        pw_stream_events result {};
        result.version = PW_VERSION_STREAM_EVENTS;
        result.process = [](void* data) {
            auto& health = *static_cast<CaptureHealth*>(data);
            if (!health.dataThread.load(std::memory_order_relaxed))
                health.dataThread.store(gettid(), std::memory_order_relaxed);
            auto* buffer = pw_stream_dequeue_buffer(health.stream);
            if (!buffer) return;
            const auto* audio = buffer->buffer;
            if (audio && audio->n_datas && audio->datas && audio->datas[0].chunk && audio->datas[0].chunk->size) {
                // Count delivered frames, including real silence. Never retain samples.
                const auto& data = audio->datas[0];
                if (!(data.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
                    const auto bytes = data.chunk->size < data.maxsize ? data.chunk->size : data.maxsize;
                    health.frames.fetch_add(bytes / sizeof(int16_t), std::memory_order_relaxed);
                }
            }
            pw_stream_queue_buffer(health.stream, buffer);
        };
        return result;
    }();
    pw_stream_add_listener(health.stream, &listener, &events, &health);

    uint8_t buffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    spa_audio_info_raw format {};
    format.format = SPA_AUDIO_FORMAT_S16;
    format.rate = kSampleRate;
    format.channels = 1;
    format.position[0] = SPA_AUDIO_CHANNEL_MONO;
    const spa_pod* params[] = {spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &format)};
    constexpr auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_RT_PROCESS);
    if (pw_stream_connect(health.stream, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params, 1) < 0) {
        pw_stream_destroy(health.stream);
        health.stream = nullptr;
    }
    return health.stream;
}

struct CaptureProbe {
    pw_core* core;
    pw_registry* registry;
    pw_metadata* filters = nullptr;
    uint32_t filtersId = PW_ID_ANY;
    uint32_t filtersVersion = 0;
    unsigned metadataTicks = 0;
    unsigned schedulingTicks = 0;
    pid_t loggedThread = 0;
    int loggedPolicy = -1, loggedPriority = -1, loggedNice = 0;
    spa_hook registryListener {}, metadataListener {}, streamListener {};
    CaptureHealth health;
    CaptureHealth compatHealth;
    spa_hook compatListener {};
    CaptureEpoch compatRequested {}, compatConnected {};
    bool requestedWarm = false;
    bool runningWarm = false;
    unsigned long long requestedProbeRetry = 0;
    unsigned long long runningProbeRetry = 0;
    unsigned retryDelay = 0;
    CaptureEpoch requestedEpoch {};
    void* liveLibrary = nullptr;
    LiveNoiseGraphControl switchNoise = nullptr;
    std::map<uint32_t, uint32_t> liveCaptures;
    pw_node* liveCapture = nullptr;
    uint32_t liveCaptureId = PW_ID_ANY;
    spa_hook liveListener {};
    uint16_t graphTag = 0;
    std::optional<float> reportedTag;
    unsigned tagRetryDelay = 0;
    bool repairingTag = false;
    LiveNoiseRequest liveRequest;
    uint64_t livePublished = 0;
    uint64_t lastDspFrames = 0;
    unsigned dspStallChecks = 0;
    bool dspStalled = false;
    bool captureBypass = false;
    bool captureFallbackReady = false;
    std::optional<bool> liveInPath;

    explicit CaptureProbe(pw_core* connection)
        : core(connection), registry(pw_core_get_registry(core, PW_VERSION_REGISTRY, 0)) {
        if (const char* directory = std::getenv("LADSPA_PATH")) {
            const auto path = std::string(directory) + "/" + kLiveNoisePlugin;
            liveLibrary = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (liveLibrary)
                switchNoise = reinterpret_cast<LiveNoiseGraphControl>(dlsym(liveLibrary, kLiveNoiseGraphControl));
        }
        if (!registry) return;
        static const pw_registry_events events = {
            PW_VERSION_REGISTRY_EVENTS,
            [](void* data, uint32_t id, uint32_t, const char* type, uint32_t version, const spa_dict* props) {
                if (!props) return;
                auto& probe = *static_cast<CaptureProbe*>(data);
                const std::string_view interface = type;
                if (interface == PW_TYPE_INTERFACE_Metadata) {
                    const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
                    if (name && std::string_view(name) == "filters" && !probe.filters) probe.bind(id, version);
                } else if (interface == PW_TYPE_INTERFACE_Node) {
                    const char* name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
                    if (name && std::string_view(name) == kLiveNoiseCapture) probe.liveCaptures.emplace(id, version);
                }
            },
            [](void* data, uint32_t id) {
                auto& probe = *static_cast<CaptureProbe*>(data);
                if (id == probe.filtersId) probe.releaseMetadata();
                probe.liveCaptures.erase(id);
                if (id == probe.liveCaptureId) probe.releaseLiveCapture();
            },
        };
        pw_registry_add_listener(registry, &registryListener, &events, this);
    }

    ~CaptureProbe() {
        health.reset();
        compatHealth.reset();
        releaseMetadata();
        releaseLiveCapture();
        if (registry) {
            spa_hook_remove(&registryListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        }
        if (liveLibrary) dlclose(liveLibrary);
    }

    void bind(uint32_t id, uint32_t version) {
        auto* next = static_cast<pw_metadata*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Metadata,
            version < PW_VERSION_METADATA ? version : PW_VERSION_METADATA, 0));
        if (!next) return;
        const bool refresh = filters != nullptr;
        if (refresh) {
            spa_hook_remove(&metadataListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(filters));
        }
        filters = next;
        filtersId = id;
        filtersVersion = version;
        metadataTicks = 0;
        static const pw_metadata_events events = {
            PW_VERSION_METADATA_EVENTS,
            [](void* data, uint32_t subject, const char* key, const char*, const char* value) -> int {
                if (subject != PW_ID_CORE) return 0;
                auto& probe = *static_cast<CaptureProbe*>(data);
                if (!key || std::string_view(key) == kWarmKey) {
                    probe.requestedWarm = key && value && std::string_view(value) == "true";
                }
                if (!key || std::string_view(key) == kProbeRetryKey) {
                    probe.requestedProbeRetry = key && value ? std::strtoull(value, nullptr, 10) : 0;
                }
                if (!key || std::string_view(key) == kEpochKey) {
                    probe.requestedEpoch = {};
                    const std::string_view epoch = value ? value : "";
                    if (key && epoch.find('/') != std::string_view::npos && epoch.size() < probe.requestedEpoch.size()) {
                        epoch.copy(probe.requestedEpoch.data(), epoch.size());
                    }
                }
                if (!key || std::string_view(key) == kCaptureStatusKey) {
                    const std::string_view status = key && value ? value : "";
                    probe.captureBypass = status == "bypass";
                    probe.captureFallbackReady = probe.captureBypass || status == "fallback";
                }
                if (!key || std::string_view(key) == kLiveInPath) {
                    probe.liveInPath.reset();
                    if (key && value) probe.liveInPath = std::string_view(value) == "true";
                }
                if (!key || std::string_view(key) == kCompatRequest) {
                    probe.compatRequested = {};
                    const std::string_view request = value ? value : "";
                    if (request.size() >= 3 && request.size() < probe.compatRequested.size() && request[1] == '/' &&
                        ((request[0] >= '2' && request[0] <= '6') || request[0] == 'L')) {
                        request.copy(probe.compatRequested.data(), request.size());
                    }
                }
                if (!key || std::string_view(key) == kLiveNoiseRequest) {
                    probe.liveRequest = key && value ? LiveNoiseRequest::parse(value) : LiveNoiseRequest{};
                    // During an update the previously installed tracker can
                    // still send a mode with no generation until it reloads.
                    const std::string_view legacy = key && value ? value : "";
                    if (!probe.liveRequest.value && legacy.size() == 1 && legacy[0] >= '1' && legacy[0] <= '6')
                        probe.liveRequest = LiveNoiseRequest::make(legacy[0] - '0', 1);
                    const uint16_t tag = probe.liveCapture && probe.liveCaptures.size() == 1 ? probe.graphTag : 0;
                    if (probe.switchNoise) probe.switchNoise(probe.liveRequest.value, tag, nullptr);
                }
                if (key && std::string_view(key) == kLiveNoiseState) probe.livePublished = LiveNoiseState::parse(value ? value : "").value;
                return 0;
            },
        };
        pw_metadata_add_listener(filters, &metadataListener, &events, this);
        if (refresh) return;
        pw_metadata_set_property(filters, PW_ID_CORE, kCompatSupport, "Spa:String", "1");
        if (switchNoise) pw_metadata_set_property(filters, PW_ID_CORE, kLivePrepareSupport, "Spa:String", "1");
    }

    void releaseMetadata() {
        if (!filters) return;
        spa_hook_remove(&metadataListener);
        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(filters));
        filters = nullptr;
        filtersId = PW_ID_ANY;
        requestedWarm = false;
        requestedProbeRetry = 0;
        requestedEpoch = {};
        compatRequested = {};
        captureBypass = false;
        captureFallbackReady = false;
        liveInPath.reset();
        liveRequest = {};
        livePublished = 0;
        if (switchNoise) switchNoise(0, 0, nullptr);
    }

    void releaseLiveCapture() {
        if (liveCapture) {
            spa_hook_remove(&liveListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(liveCapture));
        }
        liveCapture = nullptr;
        liveCaptureId = PW_ID_ANY;
        reportedTag.reset();
        tagRetryDelay = 0;
        repairingTag = false;
    }

    static void readLiveProps(void* data, int, uint32_t param, uint32_t, uint32_t, const spa_pod* pod) {
        if (param != SPA_PARAM_Props || !pod) return;
        const auto* params = spa_pod_find_prop(pod, nullptr, SPA_PROP_params);
        if (!params || !spa_pod_is_struct(&params->value)) return;
        const spa_pod* item;
        bool tagValue = false;
        const auto* first = static_cast<const spa_pod*>(SPA_POD_BODY(&params->value));
        SPA_POD_FOREACH(first, SPA_POD_BODY_SIZE(&params->value), item) {
            if (tagValue) {
                float value;
                if (spa_pod_get_float(item, &value) == 0) static_cast<CaptureProbe*>(data)->reportedTag = value;
                return;
            }
            const char* key;
            tagValue = spa_pod_get_string(item, &key) == 0 && std::string_view(key) == kGraphControlName;
        }
    }

    uint16_t tagLiveCapture() {
        // The installed mono filter has one capture node. Wait for the graph
        // to settle if two copies are registered, so either can finish running.
        if (liveCaptures.size() != 1) {
            releaseLiveCapture();
            return 0;
        }
        const auto [id, version] = *liveCaptures.begin();
        if (id == liveCaptureId) return graphTag;
        releaseLiveCapture();
        if (graphTag == UINT16_MAX) return 0;
        liveCapture = static_cast<pw_node*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Node,
            std::min(version, uint32_t{PW_VERSION_NODE}), 0));
        if (!liveCapture) return 0;
        liveCaptureId = id;
        ++graphTag;  // The installed filter starts with tag 1. Never reuse it on replacement.
        static const pw_node_events events = [] {
            pw_node_events e {};
            e.version = PW_VERSION_NODE_EVENTS;
            e.param = readLiveProps;
            return e;
        }();
        uint32_t props[] = {SPA_PARAM_Props};
        pw_node_add_listener(liveCapture, &liveListener, &events, this);
        pw_node_subscribe_params(liveCapture, props, 1);
        writeGraphTag();
        return graphTag;
    }

    void writeGraphTag() {
        tagRetryDelay = 500 / kCheckMs;
        uint8_t buffer[256];
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        spa_pod_frame object, params;
        spa_pod_builder_push_object(&builder, &object, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
        spa_pod_builder_prop(&builder, SPA_PROP_params, 0);
        spa_pod_builder_push_struct(&builder, &params);
        spa_pod_builder_string(&builder, kGraphControlName);
        spa_pod_builder_float(&builder, graphTag);
        spa_pod_builder_pop(&builder, &params);
        const auto* props = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &object));
        const int result = pw_node_set_param(liveCapture, SPA_PARAM_Props, 0, props);
        if (result < 0 && !repairingTag)
            std::fprintf(stderr, "frame-mic-diag level=warning event=filters.tag_write_failed node=%u result=%d\n",
                         liveCaptureId, result);
    }

    void verifyGraphTag(bool progressing, bool expected) {
        if (!liveCapture) return;
        if (tagRetryDelay) --tagRetryDelay;
        if (progressing) {
            if (repairingTag)
                std::fprintf(stderr, "frame-mic-diag level=notice event=filters.tag_verified node=%u tag=%u\n",
                             liveCaptureId, graphTag);
            repairingTag = false;
            return;
        }
        // A successful set_param only queued a write. The filter can still
        // have its default control on the same node after format negotiation.
        // Retry the SAME tag, including while a shadow probe drives recovery.
        // Only a matching DSP heartbeat may clear the stall watchdog.
        if (tagRetryDelay || !expected) return;
        // A reset may also lose the Props notification. Reassert once on
        // a missing heartbeat even if the cached readback still matches.
        if (reportedTag && *reportedTag == graphTag && dspStallChecks != kStallChecks) return;
        if (!repairingTag)
            std::fprintf(stderr, "frame-mic-diag level=warning event=filters.tag_retry node=%u expected=%u observed=%.1f\n",
                         liveCaptureId, graphTag, reportedTag.value_or(-1));
        repairingTag = true;
        writeGraphTag();
    }

    // Query the thread that actually delivered PCM, after the asynchronous
    // RTKit request. Keep scheduler queries and logging off the audio loop.
    void checkScheduling() {
        if (++schedulingTicks < 2000 / kCheckMs) return;
        schedulingTicks = 0;
        const pid_t tid = health.dataThread.load(std::memory_order_relaxed);
        if (!tid) return;
        const int policy = sched_getscheduler(tid);
        sched_param params {};
        if (policy < 0 || sched_getparam(tid, &params) < 0) return;
        const int nice = getpriority(PRIO_PROCESS, 0);
        if (tid == loggedThread && policy == loggedPolicy && params.sched_priority == loggedPriority &&
            nice == loggedNice) return;
        loggedThread = tid;
        loggedPolicy = policy;
        loggedPriority = params.sched_priority;
        loggedNice = nice;
        const int base = policy & ~SCHED_RESET_ON_FORK;
        const bool realtime = base == SCHED_FIFO || base == SCHED_RR;
        std::fprintf(stderr, "frame-mic-diag level=%s event=filters.scheduling control_nice=%d "
                     "data_tid=%d policy=%d priority=%d realtime=%d\n",
                     realtime ? "notice" : "warning", nice, tid, base, params.sched_priority, realtime);
    }

    void update() {
        checkScheduling();
        // PipeWire 1.6.8 can stop forwarding metadata changes to existing
        // subscribers when a different reader exits during its initial sync.
        // A new binding receives the current snapshot. Preserve the running
        // graph, selection and audio probes while that snapshot is in flight.
        // The independent path needs two snapshots (prepare and handoff)
        // within the same switch deadline, in addition to DSP warm-up.
        const unsigned refreshMs = liveInPath.value_or(true) ? 1000 : 200;
        if (filters && ++metadataTicks >= refreshMs / kCheckMs) bind(filtersId, filtersVersion);
        if (compatRequested != compatConnected) {
            compatHealth.reset();
            compatConnected = compatRequested;
            constexpr const char* targets[] = {
                "ns_source", "frame_mic_denoise_source", "frame_mic_fft_v2_source", "frame_mic_xiphrnn_source", "frame_mic_fft_v3_source",
            };
            if (compatConnected[0]) {
                const char* target = compatConnected[0] == 'L' ? kLiveNoiseSource : targets[compatConnected[0] - '2'];
                connectHealthProbe(core, compatHealth, compatListener, true, target, kCompatProbe);
            }
        }
        if (compatHealth.stream) {
            const unsigned warmFrames = compatConnected[0] == '6' ? kSampleRate * 5 / 4 :
                compatConnected[0] == '4' ? kSampleRate * 65 / 100 : kSampleRate / 4;
            compatHealth.check(compatConnected, warmFrames);
        }
        if (switchNoise) {
            uint64_t frames = 0;
            uint64_t current = switchNoise(liveRequest.value, tagLiveCapture(), &frames);
            // Monitor the selected graph even if its first DSP callback never
            // ran. Probe replacement must not reset this deadline.
            const bool monitorLive = liveInPath.value_or(!captureBypass && LiveNoiseState{current}.available(1));
            verifyGraphTag(frames != lastDspFrames, liveRequest.value && (monitorLive || compatConnected[0] == 'L'));
            // Dropping the live target is only a recovery attempt. Keep the
            // watchdog armed until the public probe confirms fallback PCM.
            const bool awaitingFallback = dspStallChecks >= kDspBypassChecks && !captureFallbackReady;
            if (liveRequest.value && requestedWarm && (monitorLive || awaitingFallback) && frames == lastDspFrames) {
                ++dspStallChecks;
            } else {
                dspStallChecks = 0;
            }
            lastDspFrames = frames;
            if (dspStallChecks == kDspBypassChecks)
                std::fprintf(stderr, "frame-mic-diag level=warning event=filters.heartbeat_missing node=%u "
                             "captures=%zu tag=%u observed=%.1f active=%d available=%d\n",
                             liveCaptureId, liveCaptures.size(), graphTag, reportedTag.value_or(-1),
                             LiveNoiseState{current}.active(), LiveNoiseState{current}.available(1));
            if (dspStallChecks >= kStallChecks) current &= ~(uint64_t{7} << 8);
            if (dspStallChecks >= kDspBypassChecks) current |= kLiveNoiseStalled;
            // Give the tracker a chance to restore the public input before
            // restarting a graph that cannot be released through its policy.
            dspStalled = dspStallChecks >= (compatRequested[0] == 'L' ? kDspRecoveryChecks : kDspRestartChecks);
            if (filters && current != livePublished) {
                const auto value = std::to_string(current);
                if (pw_metadata_set_property(filters, PW_ID_CORE, kLiveNoiseState, "Spa:String", value.c_str()) >= 0)
                    livePublished = current;
            }
        }
        const auto state = health.stream ? pw_stream_get_state(health.stream, nullptr) : PW_STREAM_STATE_UNCONNECTED;
        const bool retryRequested = requestedWarm && runningProbeRetry != requestedProbeRetry;
        if (retryRequested || runningWarm != requestedWarm || state == PW_STREAM_STATE_ERROR ||
            state == PW_STREAM_STATE_UNCONNECTED) {
            if (retryDelay && !retryRequested && runningWarm == requestedWarm) {
                --retryDelay;
                return;
            }
            health.reset();
            runningWarm = requestedWarm;
            runningProbeRetry = requestedProbeRetry;
            retryDelay = 2000 / kCheckMs;
            if (!connectHealthProbe(core, health, streamListener, runningWarm)) {
                std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
                return;
            }
        }
        if (retryDelay) --retryDelay;
        const unsigned warmFrames = requestedEpoch[0] == '6' ? kSampleRate * 5 / 4 : kSampleRate / 4;
        health.check(runningWarm ? requestedEpoch : CaptureEpoch{}, warmFrames);
    }
};

}  // namespace

int runFilterHost(const char* configPath) {
    prctl(PR_SET_NAME, "frame-mic-audio", 0, 0, 0);
    setenv("PIPEWIRE_INTERNAL", "1", 1);
    pw_init(nullptr, nullptr);
    auto* mainLoop = pw_main_loop_new(nullptr);
    if (!mainLoop) {
        pw_deinit();
        return 1;
    }
    auto* loop = pw_main_loop_get_loop(mainLoop);
    const auto quit = [](void* data, int) { pw_main_loop_quit(static_cast<pw_main_loop*>(data)); };
    pw_loop_add_signal(loop, SIGINT, quit, mainLoop);
    pw_loop_add_signal(loop, SIGTERM, quit, mainLoop);
    auto* context = pw_context_new(loop, pw_properties_new(PW_KEY_CONFIG_NAME, configPath, nullptr), 0);
    if (!context) {
        std::fprintf(stderr, "frame-mic-diag event=filters.start_failed reason=context\n");
        pw_main_loop_destroy(mainLoop);
        pw_deinit();
        return 1;
    }

    auto* core = pw_context_connect(context, nullptr, 0);
    int result = 1;
    if (core) {
        struct ConnectionState {
            pw_main_loop* loop;
            bool disconnected = false;
        } connection {mainLoop};
        static const pw_core_events coreEvents = [] {
            pw_core_events events {};
            events.version = PW_VERSION_CORE_EVENTS;
            events.error = [](void* data, uint32_t id, int, int result, const char*) {
                if (id != PW_ID_CORE || (result != -EPIPE && result != -ECONNRESET)) return;
                auto& connection = *static_cast<ConnectionState*>(data);
                connection.disconnected = true;
                pw_main_loop_quit(connection.loop);
            };
            return events;
        }();
        spa_hook coreListener {};
        pw_core_add_listener(core, &coreListener, &coreEvents, &connection);
        // Own the silent monitor in the optional host, after the native graph
        // is available. The proxy releases the node when this host exits.
        auto* silenceProperties = pw_properties_new(
            "factory.name", "support.null-audio-sink",
            PW_KEY_NODE_NAME, "frame_mic_protected_silence",
            PW_KEY_NODE_DESCRIPTION, "Frame Mic Tuner protected silence",
            PW_KEY_MEDIA_CLASS, "Stream/Input/Audio",
            PW_KEY_NODE_VIRTUAL, "true",
            PW_KEY_NODE_AUTOCONNECT, "false",
            "state.restore-props", "false", "state.restore-target", "false",
            "adapter.auto-port-config", "{ mode = dsp monitor = true position = preserve }",
            "audio.position", "[ FL FR ]", nullptr);
        pw_proxy* silence = nullptr;
        if (silenceProperties) {
            silence = static_cast<pw_proxy*>(pw_core_create_object(
                core, "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &silenceProperties->dict, 0));
            pw_properties_free(silenceProperties);
        }
        CaptureProbe probe(core);
        struct Tick {
            CaptureProbe& probe;
            pw_main_loop* loop;
        } tick {probe, mainLoop};
        auto* timer = pw_loop_add_timer(loop, [](void* data, uint64_t) {
            auto& tick = *static_cast<Tick*>(data);
            tick.probe.update();
            if (tick.probe.dspStalled) {
                std::fprintf(stderr, "frame-mic-diag level=warning event=filters.dsp_stalled action=restart_host\n");
                pw_main_loop_quit(tick.loop);
            }
        }, &tick);
        if (timer) {
            timespec interval {0, kCheckMs * 1000000L};
            timespec start {0, 1};
            if (pw_loop_update_timer(loop, timer, &start, &interval, false) >= 0) {
                result = pw_main_loop_run(mainLoop) < 0 || connection.disconnected || probe.dspStalled ? 1 : 0;
            }
            pw_loop_destroy_source(loop, timer);
        } else {
            std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
        }
        if (silence) pw_proxy_destroy(silence);
        spa_hook_remove(&coreListener);
    }
    if (core) pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(mainLoop);
    pw_deinit();
    return result;
}
