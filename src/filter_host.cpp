#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>

#include <sys/prctl.h>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {

constexpr char kHealthKey[] = "frame-mic.capture-health";
constexpr char kWarmKey[] = "frame-mic.capture-warm";
constexpr char kEpochKey[] = "frame-mic.capture-epoch";
constexpr char kFrameSource[] = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr unsigned kCheckMs = 100;
constexpr unsigned kStallChecks = 4;
using CaptureEpoch = std::array<char, 1024>;

struct CaptureHealth {
    pw_stream* stream = nullptr;
    std::atomic<unsigned> buffers {0};
    unsigned lastBuffers = 0;
    unsigned stalled = 0;
    std::string_view health = "waiting";
    bool flowing = false;
    CaptureEpoch requestedEpoch {}, publishedEpoch {};

    void check(const CaptureEpoch& epoch) {
        const unsigned current = buffers.load(std::memory_order_relaxed);
        const bool advanced = current != lastBuffers;
        const bool epochChanged = epoch != requestedEpoch;
        requestedEpoch = epoch;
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
        lastBuffers = current;
        CaptureEpoch confirmed {};
        if (std::string_view(next) == "flowing" && !epochChanged && requestedEpoch[0] != '\0') {
            // A new epoch needs a buffer after the timer sampled its baseline.
            // Keep the acknowledgement through short gaps once that buffer arrived.
            if (advanced || publishedEpoch == requestedEpoch) confirmed = requestedEpoch;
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
                // Count delivered buffers, including silence. Never read or retain samples.
                health.buffers.fetch_add(1, std::memory_order_relaxed);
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
    format.rate = 48000;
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
    spa_hook registryListener {}, metadataListener {}, streamListener {};
    CaptureHealth health;
    bool requestedWarm = false;
    bool runningWarm = false;
    unsigned retryDelay = 0;
    CaptureEpoch requestedEpoch {};

    explicit CaptureProbe(pw_core* connection)
        : core(connection), registry(pw_core_get_registry(core, PW_VERSION_REGISTRY, 0)) {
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
                if (!key || std::string_view(key) == kEpochKey) {
                    probe.requestedEpoch = {};
                    const std::string_view epoch = value ? value : "";
                    if (key && epoch.find('/') != std::string_view::npos && epoch.size() < probe.requestedEpoch.size()) {
                        epoch.copy(probe.requestedEpoch.data(), epoch.size());
                    }
                }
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
        requestedEpoch = {};
    }

    void update() {
        if (!health.stream || runningWarm != requestedWarm ||
            pw_stream_get_state(health.stream, nullptr) == PW_STREAM_STATE_ERROR) {
            if (retryDelay && runningWarm == requestedWarm) {
                --retryDelay;
                return;
            }
            if (health.stream) pw_stream_destroy(health.stream);
            health.buffers.store(0, std::memory_order_relaxed);
            health.lastBuffers = health.stalled = 0;
            health.health = "waiting";
            health.flowing = false;
            health.requestedEpoch = health.publishedEpoch = {};
            runningWarm = requestedWarm;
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
    if (core) {
        CaptureProbe probe(core);
        auto* timer = pw_loop_add_timer(loop, [](void* data, uint64_t) { static_cast<CaptureProbe*>(data)->update(); }, &probe);
        if (timer) {
            timespec interval {0, kCheckMs * 1000000L};
            timespec start {0, 1};
            pw_loop_update_timer(loop, timer, &start, &interval, false);
        } else {
            std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
        }
        pw_main_loop_run(mainLoop);
        if (timer) pw_loop_destroy_source(loop, timer);
    }
    if (core) pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(mainLoop);
    pw_deinit();
    return core ? 0 : 1;
}
