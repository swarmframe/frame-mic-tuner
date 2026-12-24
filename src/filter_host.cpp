#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <sys/prctl.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {

constexpr char kHealthKey[] = "frame-mic.capture-health";
constexpr char kFrameSource[] = "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source";
constexpr unsigned kCheckMs = 100;
constexpr unsigned kStallChecks = 4;

struct CaptureHealth {
    pw_stream* stream = nullptr;
    std::atomic<unsigned> buffers {0};
    unsigned lastBuffers = 0;
    unsigned stalled = 0;
    std::string_view health = "waiting";

    void check() {
        const unsigned current = buffers.load(std::memory_order_relaxed);
        const char* next = "waiting";
        if (pw_stream_get_state(stream, nullptr) == PW_STREAM_STATE_STREAMING) {
            if (current != lastBuffers) stalled = 0;
            else if (stalled < kStallChecks) ++stalled;
            next = stalled == kStallChecks ? "stalled" : "checking";
        } else {
            stalled = 0;
        }
        lastBuffers = current;
        if (next == health) return;
        const spa_dict_item props[] = {{kHealthKey, next}};
        const spa_dict dict = SPA_DICT_INIT_ARRAY(props);
        if (pw_stream_update_properties(stream, &dict) >= 0) health = next;
    }
};

static_assert(std::atomic<unsigned>::is_always_lock_free);

pw_stream* connectHealthProbe(pw_core* core, CaptureHealth& health, spa_hook& listener) {
    auto* props = pw_properties_new(PW_KEY_NODE_NAME, "frame-mic-tuner-capture-health",
                                    PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                                    PW_KEY_NODE_VIRTUAL, "true", PW_KEY_NODE_PASSIVE, "true",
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

    CaptureHealth health;
    spa_hook listener {};
    auto* core = pw_context_connect(context, nullptr, 0);
    spa_source* timer = nullptr;
    if (core && connectHealthProbe(core, health, listener)) {
        timer = pw_loop_add_timer(loop, [](void* data, uint64_t) { static_cast<CaptureHealth*>(data)->check(); }, &health);
        if (timer) {
            timespec interval {0, kCheckMs * 1000000L};
            pw_loop_update_timer(loop, timer, &interval, &interval, false);
        }
    }
    if (!timer) std::fprintf(stderr, "frame-mic-diag event=filters.capture_probe_unavailable\n");
    pw_main_loop_run(mainLoop);
    if (timer) pw_loop_destroy_source(loop, timer);
    if (health.stream) pw_stream_destroy(health.stream);
    if (core) pw_core_disconnect(core);
    pw_context_destroy(context);
    pw_main_loop_destroy(mainLoop);
    pw_deinit();
    return 0;
}
