#include "live_noise.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>

#include <sys/prctl.h>
#include <dlfcn.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace {

constexpr char kHealthKey[] = "frame-mic.capture-health";
constexpr char kWarmKey[] = "frame-mic.capture-warm";
constexpr char kProbeRetryKey[] = "frame-mic.capture-probe-retry";
constexpr char kEpochKey[] = "frame-mic.capture-epoch";
constexpr char kFrameSource[] = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr unsigned kCheckMs = 100;
constexpr unsigned kStallChecks = 4;
constexpr unsigned kSampleRate = 48000;
using CaptureEpoch = std::array<char, 1024>;

struct CaptureHealth {
    pw_stream* stream = nullptr;
    std::atomic<unsigned> frames {0};
    unsigned lastFrames = 0;
    unsigned epochStartFrames = 0;
    unsigned stalled = 0;
    std::string_view health = "waiting";
    bool flowing = false;
    CaptureEpoch requestedEpoch {}, publishedEpoch {};

    void check(const CaptureEpoch& epoch) {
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
            // Warm the filter with fresh frames from this graph. FFT-Experimental
            // has a longer initial adaptation and fricative protection window.
            const unsigned warmFrames = epoch[0] == '6' && epoch[1] == '/'
                ? kSampleRate * 5 / 4 : kSampleRate / 4;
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

pw_stream* connectHealthProbe(pw_core* core, CaptureHealth& health, spa_hook& listener, bool warm) {
    auto* props = pw_properties_new(PW_KEY_NODE_NAME, "frame-mic-tuner-capture-health",
                                    PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                    PW_KEY_NODE_VIRTUAL, "true", PW_KEY_NODE_PASSIVE, warm ? "false" : "true",
                                    kWarmKey, warm ? "true" : "false",
                                    PW_KEY_TARGET_OBJECT, kFrameSource, "node.dont-move", "true",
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
    using SwitchNoise = unsigned (*)(unsigned);
    pw_core* core;
    pw_registry* registry;
    pw_metadata* filters = nullptr;
    uint32_t filtersId = PW_ID_ANY;
    spa_hook registryListener {}, metadataListener {}, streamListener {};
    CaptureHealth health;
    bool requestedWarm = false;
    bool runningWarm = false;
    unsigned long long requestedProbeRetry = 0;
    unsigned long long runningProbeRetry = 0;
    unsigned retryDelay = 0;
    CaptureEpoch requestedEpoch {};
    void* liveLibrary = nullptr;
    SwitchNoise switchNoise = nullptr;
    unsigned liveRequest = 0, livePublished = 0;

    explicit CaptureProbe(pw_core* connection)
        : core(connection), registry(pw_core_get_registry(core, PW_VERSION_REGISTRY, 0)) {
        if (const char* directory = std::getenv("LADSPA_PATH")) {
            const auto path = std::string(directory) + "/" + kLiveNoisePlugin;
            liveLibrary = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (liveLibrary) switchNoise = reinterpret_cast<SwitchNoise>(dlsym(liveLibrary, "frame_mic_live_noise"));
        }
        if (!registry) return;
        static const pw_registry_events events = {
            PW_VERSION_REGISTRY_EVENTS,
            [](void* data, uint32_t id, uint32_t, const char* type, uint32_t version, const spa_dict* props) {
                if (std::string_view(type) != PW_TYPE_INTERFACE_Metadata || !props) return;
                const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
                auto& probe = *static_cast<CaptureProbe*>(data);
                if (name && std::string_view(name) == "filters" && !probe.filters) probe.bind(id, version);
            },
            [](void* data, uint32_t id) {
                auto& probe = *static_cast<CaptureProbe*>(data);
                if (id == probe.filtersId) probe.releaseMetadata();
            },
        };
        pw_registry_add_listener(registry, &registryListener, &events, this);
    }

    ~CaptureProbe() {
        if (health.stream) pw_stream_destroy(health.stream);
        releaseMetadata();
        if (registry) {
            spa_hook_remove(&registryListener);
            pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry));
        }
        if (liveLibrary) dlclose(liveLibrary);
    }

    void bind(uint32_t id, uint32_t version) {
        filters = static_cast<pw_metadata*>(pw_registry_bind(registry, id, PW_TYPE_INTERFACE_Metadata,
            version < PW_VERSION_METADATA ? version : PW_VERSION_METADATA, 0));
        if (!filters) return;
        filtersId = id;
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
                if (!key || std::string_view(key) == kLiveNoiseRequest) {
                    const auto requested = value ? std::string_view(value) : std::string_view{};
                    probe.liveRequest = key && requested.size() == 1 && requested[0] >= '1' && requested[0] <= '6'
                        ? static_cast<unsigned>(requested[0] - '0') : 0;
                }
                if (key && std::string_view(key) == kLiveNoiseState) probe.livePublished = LiveNoiseState::parse(value ? value : "").value;
                return 0;
            },
        };
        pw_metadata_add_listener(filters, &metadataListener, &events, this);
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
        liveRequest = livePublished = 0;
    }

    void update() {
        if (switchNoise) {
            const unsigned current = switchNoise(liveRequest);
            if (filters && current != livePublished) {
                char value[16];
                std::snprintf(value, sizeof(value), "%u", current);
                if (pw_metadata_set_property(filters, PW_ID_CORE, kLiveNoiseState, "Spa:String", value) >= 0)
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
            if (health.stream) pw_stream_destroy(health.stream);
            health.frames.store(0, std::memory_order_relaxed);
            health.lastFrames = health.epochStartFrames = health.stalled = 0;
            health.health = "waiting";
            health.flowing = false;
            health.requestedEpoch = health.publishedEpoch = {};
            runningWarm = requestedWarm;
            runningProbeRetry = requestedProbeRetry;
            retryDelay = 2000 / kCheckMs;
            if (!connectHealthProbe(core, health, streamListener, runningWarm)) {
                std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
                return;
            }
        }
        if (retryDelay) --retryDelay;
        health.check(runningWarm ? requestedEpoch : CaptureEpoch{});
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
        CaptureProbe probe(core);
        auto* timer = pw_loop_add_timer(loop, [](void* data, uint64_t) { static_cast<CaptureProbe*>(data)->update(); }, &probe);
        if (timer) {
            timespec interval {0, kCheckMs * 1000000L};
            timespec start {0, 1};
            if (pw_loop_update_timer(loop, timer, &start, &interval, false) >= 0) {
                result = pw_main_loop_run(mainLoop) < 0 || connection.disconnected ? 1 : 0;
            }
            pw_loop_destroy_source(loop, timer);
        } else {
            std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
        }
        spa_hook_remove(&coreListener);
    }
    if (core) pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(mainLoop);
    pw_deinit();
    return result;
}
