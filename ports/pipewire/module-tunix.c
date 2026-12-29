// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * User-session PipeWire endpoint. The graph is an ordinary native client.
 * Its stereo bus, gain and links are local to this session. Hardware format
 * conversion, device choice, recording approval and DMA remain with Tunix.
 *
 * Uses PipeWire's MIT-licensed filter driver interface, following the cycle
 * sequencing in src/modules/module-jack-tunnel.c (Wim Taymans).
 */
#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <pipewire/impl.h>
#include <pipewire/filter.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/props.h>
#include <spa/utils/string.h>
#include <spa/utils/result.h>
#include <tunix/audio.h>

struct bridge {
    struct pw_context* context;
    struct pw_core* core;
    struct pw_filter* filter;
    struct spa_hook module_listener, filter_listener, globals;
    struct spa_source *rescan, *lost;
    uint64_t newest_node, retired_through;
    atomic_bool disconnected;
    struct pw_loop *main_loop, *loop;
    void *left, *right;
    uint32_t quantum, rate, capacity;
    bool mute;
    float volume[2];
    _Atomic float gain[2];

    // Main loop opens/closes PCM. Only the data loop uses it while armed.
    struct tunix_audio_stream* pcm;
    struct spa_source *timer, *peer;
    struct spa_io_position* position;
    uint64_t frames, ns, missed;
    bool running, triggered, pending;
};

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * SPA_NSEC_PER_SEC + t.tv_nsec;
}

static int arm(struct bridge* b, uint64_t ns) {
    struct timespec when = {ns / SPA_NSEC_PER_SEC, ns % SPA_NSEC_PER_SEC};
    return pw_loop_update_timer(b->loop, b->timer, &when, NULL, true);
}

static void lost(struct bridge* b) {
    if (atomic_exchange(&b->disconnected, true))
        return;
    pw_loop_update_timer(b->loop, b->timer, NULL, NULL, false);
    pw_loop_signal_event(b->main_loop, b->lost);
}

// A killed provider cannot publish an error to our full shared queue. Watch
// the control channel for liveness, with normal period notifications off.
static void hangup(void* data, int fd, uint32_t events) {
    struct bridge* b = data;
    (void)fd;
    (void)events;
    pw_loop_update_io(b->loop, b->peer, 0);
    lost(b);
}

/* Device completions can arrive in bursts. A graph with async clients
 * needs time between requests, even while prefilling the hardware FIFO.
 * In steady state steer each deadline by 1/32 of the measured fill error,
 * limiting corrections to 1/8 of a cycle. Never spin on a late deadline. */
static void kick(void* data, uint64_t count) {
    (void)count;
    struct bridge* b = data;
    const uint64_t ns = now();
    const int64_t period = (uint64_t)b->quantum * SPA_NSEC_PER_SEC / b->rate;
    struct tunix_audio_status status;
    if (!b->position || !pw_filter_is_driving(b->filter)) {
        arm(b, ns + period);
        return;
    }
    if (tunix_audio_query(b->pcm, &status) < 0) {
        if (errno == EAGAIN)
            arm(b, ns + period / 2);
        else
            lost(b);
        return;
    }
    if (status.available < b->quantum) {
        arm(b, ns + period / 2);
        return;
    }
    if (b->pending)
        b->missed++;
    b->pending = true;
    int64_t error = (int64_t)status.available - (b->capacity / 2 + b->quantum / 2);
    int64_t trim = (int64_t)((double)error * period / (b->quantum * 32.0));
    uint64_t delta = b->running ? period - SPA_CLAMP(trim, -period / 8, period / 8) : period;
    // Packets already prefetched by the device have left the client ring.
    // Recover lead only if the *combined* queue is low. Separate startup
    // pacing from the physical clock rate reported to resamplers.
    if (!b->running)
        b->ns = ns + period / 2;
    else if (status.delay < b->capacity / 2 + b->quantum)
        b->ns = ns + period / 4;
    else
        b->ns = SPA_MAX(b->ns + delta, ns + period / 2);
    struct spa_io_clock* clock = &b->position->clock;
    clock->nsec = ns;
    clock->next_nsec = b->ns;
    clock->position = b->frames;
    clock->rate = clock->target_rate = SPA_FRACTION(1, b->rate);
    clock->duration = clock->target_duration = b->quantum;
    clock->rate_diff = (double)period / delta;
    clock->delay = status.delay;
    b->triggered = true;
    if (arm(b, b->ns) < 0 || pw_filter_trigger_process(b->filter) < 0)
        lost(b);
}

// Hold each buffer through the interleave. Unlinked or empty channels are silent.
static const float* samples(void* port, struct pw_buffer** hold, uint32_t frames) {
    *hold = pw_filter_dequeue_buffer(port);
    if (!*hold || !(*hold)->buffer->n_datas)
        return NULL;
    const struct spa_data* d = (*hold)->buffer->datas;
    if (!d->data || !d->chunk)
        return NULL;
    uint32_t offset = d->chunk->offset;
    if (offset > d->maxsize || offset % sizeof(float) ||
        frames > (d->maxsize - offset) / sizeof(float) || frames > d->chunk->size / sizeof(float))
        return NULL;
    return (const float*)((const char*)d->data + offset);
}

static void process(void* data, struct spa_io_position* position) {
    struct bridge* b = data;
    // A driving sink is called once to release the graph, then once with
    // completed input buffers. Only the second invocation consumes samples.
    if (b->triggered) {
        b->triggered = false;
        return;
    }
    if (!position || !b->timer || !b->pending)
        return;
    b->pending = false;
    struct pw_buffer *left, *right;
    uint32_t frames = b->quantum;
    const float* l = samples(b->left, &left, frames);
    const float* r = samples(b->right, &right, frames);
    float gl = atomic_load_explicit(&b->gain[0], memory_order_relaxed);
    float gr = atomic_load_explicit(&b->gain[1], memory_order_relaxed);
    uint32_t offset = 0;
    while (offset < frames) {
        void* addr;
        uint32_t count = frames - offset;
        if (tunix_audio_begin(b->pcm, &addr, &count) < 0)
            break;
        float* out = addr;
        for (uint32_t i = 0; i < count; ++i) {
            out[2 * i] = l ? l[offset + i] * gl : 0;
            out[2 * i + 1] = r ? r[offset + i] * gr : 0;
        }
        if (tunix_audio_commit(b->pcm, count) < 0)
            break;
        offset += count;
    }
    if (left)
        pw_filter_queue_buffer(b->left, left);
    if (right)
        pw_filter_queue_buffer(b->right, right);
    if (offset != frames) {
        lost(b);
        return;
    }
    b->frames += frames;
    if (!b->running && b->frames >= b->capacity) {
        if (tunix_audio_start(b->pcm) < 0)
            lost(b);
        else
            b->running = true;
    }
}

// Serialize timer registration and removal with the graph callbacks. Drain
// outside the data loop, including the last samples of sub-period effects.
static int active(struct spa_loop* loop, bool async, uint32_t start, const void* data, size_t size,
                  void* arg) {
    (void)loop;
    (void)async;
    (void)data;
    (void)size;
    struct bridge* b = arg;
    if (start) {
        b->frames = b->missed = 0;
        b->ns = now();
        int fd = tunix_audio_poll_fd(b->pcm, 0);
        if (fd < 0)
            return -errno;
        b->timer = pw_loop_add_timer(b->loop, kick, b);
        if (!b->timer)
            return -errno;
        b->peer =
            pw_loop_add_io(b->loop, fd, SPA_IO_IN | SPA_IO_HUP | SPA_IO_ERR, false, hangup, b);
        return b->peer ? arm(b, b->ns) : -errno;
    }
    if (b->peer)
        pw_loop_destroy_source(b->loop, b->peer);
    b->peer = NULL;
    if (b->timer)
        pw_loop_destroy_source(b->loop, b->timer);
    b->timer = NULL;
    b->pending = b->triggered = false;
    return 0;
}

static void stop(struct bridge* b) {
    if (!b->pcm)
        return;
    pw_loop_locked(b->loop, active, 0, NULL, 0, b);
    if (!atomic_load(&b->disconnected) && b->frames && (b->running || !tunix_audio_start(b->pcm))) {
        if (tunix_audio_drain(b->pcm, now() + SPA_NSEC_PER_SEC) < 0)
            pw_log_warn("Tunix playback drain failed: %m");
    }
    struct tunix_audio_status status;
    if (!tunix_audio_query(b->pcm, &status))
        pw_log_info("Tunix playback frames=%lu missed=%lu xruns=%lu", b->frames, b->missed,
                    status.xruns);
    b->running = false;
    tunix_audio_close(b->pcm);
    b->pcm = NULL;
}

static int publish_sink(struct bridge* b);

// A PipeWire filter in ERROR cannot serve a new link. Withdraw just the
// output node on the main loop, outside of a filter or process callback.
// The replacement opens the current default lazily on a new stream. Do
// not automatically redirect clients from the retired device to that sink.
static void device_lost(void* data, uint64_t count) {
    (void)count;
    struct bridge* b = data;
    if (!atomic_load(&b->disconnected))
        return;
    b->retired_through = b->newest_node;
    stop(b);
    pw_filter_destroy(b->filter);
    b->filter = NULL;
    b->position = NULL;
    atomic_store(&b->disconnected, false);
    int rc = publish_sink(b);
    if (rc < 0)
        pw_log_error("Cannot publish new Tunix sink: %s", spa_strerror(rc));
}

static void state(void* data, enum pw_filter_state old, enum pw_filter_state next,
                  const char* message) {
    (void)message;
    struct bridge* b = data;
    if (old == PW_FILTER_STATE_STREAMING)
        stop(b);
    if (next != PW_FILTER_STATE_STREAMING)
        return;
    struct tunix_audio_config config = {.format = {b->rate, 2, TU_AUDIO_F32, 3},
                                        .direction = TU_AUDIO_PLAYBACK,
                                        .period = b->quantum,
                                        .capacity = b->capacity,
                                        .name = "PipeWire session"};
    if (tunix_audio_open(&config, &b->pcm)) {
        pw_log_warn("Cannot open Tunix playback: %m");
        atomic_store(&b->disconnected, true);
        pw_loop_signal_event(b->main_loop, b->lost);
        return;
    }
    atomic_store(&b->disconnected, false);
    b->loop = pw_filter_get_data_loop(b->filter);
    int rc = pw_loop_locked(b->loop, active, 1, NULL, 0, b);
    if (rc < 0) {
        pw_log_warn("Cannot start Tunix audio clock: %s", spa_strerror(rc));
        atomic_store(&b->disconnected, true);
        pw_loop_signal_event(b->main_loop, b->lost);
    }
}

static void io_changed(void* data, void* port, uint32_t id, void* ptr, uint32_t size) {
    struct bridge* b = data;
    if (!port && id == SPA_IO_Position)
        b->position = size >= sizeof(struct spa_io_position) ? ptr : NULL;
}

static const struct spa_pod* properties(struct bridge* b, struct spa_pod_builder* builder) {
    return spa_pod_builder_add_object(builder, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                      SPA_PROP_mute, SPA_POD_Bool(b->mute), SPA_PROP_channelVolumes,
                                      SPA_POD_Array(sizeof(float), SPA_TYPE_Float, 2, b->volume));
}

static void param_changed(void* data, void* port, uint32_t id, const struct spa_pod* param) {
    struct bridge* b = data;
    if (port || id != SPA_PARAM_Props || !param || !spa_pod_is_object(param))
        return;
    const struct spa_pod_prop* prop;
    SPA_POD_OBJECT_FOREACH((const struct spa_pod_object*)param, prop) {
        float gain[2];
        if (prop->key == SPA_PROP_mute)
            spa_pod_get_bool(&prop->value, &b->mute);
        if (prop->key == SPA_PROP_channelVolumes) {
            uint32_t n = spa_pod_copy_array(&prop->value, SPA_TYPE_Float, gain, 2);
            if (n && n <= 2) {
                for (unsigned i = 0; i < 2; ++i) {
                    float g = gain[i % n];
                    b->volume[i] = !(g > 0.0f) ? 0.0f : SPA_MIN(g, 1.0f);
                }
            }
        }
    }
    for (unsigned i = 0; i < 2; ++i)
        atomic_store_explicit(&b->gain[i], b->mute ? 0.0f : b->volume[i], memory_order_relaxed);
    uint8_t buffer[256];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const struct spa_pod* props = properties(b, &builder);
    if (props)
        pw_filter_update_params(b->filter, NULL, &props, 1);
}

static const struct pw_filter_events filter_events = {
    PW_VERSION_FILTER_EVENTS, .state_changed = state, .process = process, .io_changed = io_changed,
    .param_changed = param_changed};

// A small default linking policy, independent of the graph driver. Respect
// explicit targets, already-linked ports, and manual JACK patching.
struct routes {
    struct pw_global *sink, *source;
    uint64_t retired_through;
};

static int find_share(void* data, struct pw_global* g) {
    if (!pw_global_is_type(g, PW_TYPE_INTERFACE_Node))
        return 0;
    struct routes* routes = data;
    const struct pw_properties* p = pw_impl_node_get_properties(pw_global_get_object(g));
    if (spa_streq(pw_properties_get(p, PW_KEY_NODE_NAME), "tunix.shared-input") &&
        spa_streq(pw_properties_get(p, PW_KEY_MEDIA_CLASS), "Audio/Source")) {
        routes->source = g;
        return 1;
    }
    return 0;
}

static int auto_link(void* data, struct pw_global* g) {
    if (!pw_global_is_type(g, PW_TYPE_INTERFACE_Port))
        return 0;
    struct routes* routes = data;
    struct pw_impl_port* p = pw_global_get_object(g);
    bool play = pw_impl_port_get_direction(p) == PW_DIRECTION_OUTPUT;
    struct pw_impl_node* node = pw_impl_port_get_node(p);
    if (play && routes->retired_through) {
        struct pw_global* owner = pw_impl_node_get_global(node);
        if (!owner || pw_global_get_serial(owner) <= routes->retired_through)
            return 0;
    }
    const struct pw_properties* props = pw_impl_node_get_properties(node);
    if (pw_impl_port_is_linked(p) ||
        !spa_streq(pw_properties_get(props, PW_KEY_MEDIA_CLASS),
                   play ? "Stream/Output/Audio" : "Stream/Input/Audio") ||
        !pw_properties_get_bool(props, PW_KEY_NODE_AUTOCONNECT, true))
        return 0;

    struct pw_global* global = play ? routes->sink : routes->source;
    if (!global || !pw_global_is_type(global, PW_TYPE_INTERFACE_Node))
        return 0;
    const char* target = pw_properties_get(props, PW_KEY_TARGET_OBJECT);
    if (target && !spa_streq(target, play ? "tunix.output" : "tunix.shared-input")) {
        uint64_t serial;
        if (!spa_atou64(target, &serial, 10) || serial != pw_global_get_serial(global))
            return 0;
    }
    struct pw_impl_node* device = pw_global_get_object(global);
    const char* ch = pw_properties_get(pw_impl_port_get_properties(p), PW_KEY_AUDIO_CHANNEL);
    bool mono = spa_streq(ch, "MONO") || spa_streq(ch, "FC");
    for (unsigned i = 0; i < 2; ++i) {
        if (!mono && (ch ? !spa_streq(ch, i ? "FR" : "FL") : pw_impl_port_get_id(p) != i))
            continue;
        struct pw_impl_port* dest =
            pw_impl_node_find_port(device, play ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, i);
        if (!dest)
            continue;
        struct pw_impl_link* link = pw_context_create_link(
            pw_global_get_context(g), play ? p : dest, play ? dest : p, NULL, NULL, 0);
        if (!link)
            pw_log_warn("Cannot create Tunix audio link: %m");
        else if (pw_impl_link_register(link, NULL) < 0)
            pw_impl_link_destroy(link);
    }
    return 0;
}

static void rescan(void* data, uint64_t count) {
    (void)count;
    struct bridge* b = data;
    struct routes routes = {
        .sink =
            b->filter ? pw_context_find_global(b->context, pw_filter_get_node_id(b->filter)) : NULL,
        .retired_through = b->retired_through};
    pw_context_for_each_global(b->context, find_share, &routes);
    pw_context_for_each_global(b->context, auto_link, &routes);
}

static void global_added(void* data, struct pw_global* g) {
    struct bridge* b = data;
    if (pw_global_is_type(g, PW_TYPE_INTERFACE_Node))
        b->newest_node = SPA_MAX(b->newest_node, pw_global_get_serial(g));
    if (pw_global_is_type(g, PW_TYPE_INTERFACE_Port) ||
        pw_global_is_type(g, PW_TYPE_INTERFACE_Node))
        pw_loop_signal_event(b->main_loop, b->rescan);
}

// Core proxies are destroyed before module destructors during context exit.
// Retire our own objects once, while the core and data loop are still live.
static void disconnect_graph(void* data) {
    struct bridge* b = data;
    if (!b->context)
        return;
    spa_hook_remove(&b->globals);
    stop(b);
    if (b->rescan)
        pw_loop_destroy_source(b->main_loop, b->rescan);
    if (b->lost)
        pw_loop_destroy_source(b->main_loop, b->lost);
    if (b->filter)
        pw_filter_destroy(b->filter);
    if (b->core)
        pw_core_disconnect(b->core);
    b->context = NULL;
}

static const struct pw_context_events context_events = {
    PW_VERSION_CONTEXT_EVENTS, .global_added = global_added, .destroy = disconnect_graph};

static void finish(void* data) {
    disconnect_graph(data);
    free(data);
}

static const struct pw_impl_module_events module_events = {PW_VERSION_IMPL_MODULE_EVENTS,
                                                           .destroy = finish};

static void* port(struct bridge* b, const char* channel, const char* name) {
    return pw_filter_add_port(b->filter, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS, 1,
                              pw_properties_new(PW_KEY_FORMAT_DSP, "32 bit float mono audio",
                                                PW_KEY_PORT_NAME, name, PW_KEY_PORT_TERMINAL,
                                                "true", PW_KEY_PORT_PHYSICAL, "true",
                                                PW_KEY_AUDIO_CHANNEL, channel, NULL),
                              NULL, 0);
}

static int publish_sink(struct bridge* b) {
    struct pw_properties* props =
        pw_properties_new(PW_KEY_NODE_NAME, "tunix.output", PW_KEY_MEDIA_CLASS, "Audio/Sink",
                          PW_KEY_NODE_DESCRIPTION, "Tunix default output", PW_KEY_PRIORITY_SESSION,
                          "1000", PW_KEY_PRIORITY_DRIVER, "26000", PW_KEY_NODE_AUTOCONNECT, "false",
                          PW_KEY_AUDIO_CHANNELS, "2", SPA_KEY_AUDIO_POSITION, "[ FL FR ]", NULL);
    if (!props)
        return -ENOMEM;
    pw_properties_setf(props, PW_KEY_NODE_FORCE_RATE, "%u", b->rate);
    pw_properties_setf(props, PW_KEY_NODE_FORCE_QUANTUM, "%u", b->quantum);
    b->filter = pw_filter_new(b->core, "Tunix Audio", props);
    if (!b->filter)
        return -ENOMEM;
    pw_filter_add_listener(b->filter, &b->filter_listener, &filter_events, b);
    b->left = port(b, "FL", "playback_FL");
    b->right = port(b, "FR", "playback_FR");
    if (!b->left || !b->right)
        return -ENOMEM;
    uint8_t buffer[1024];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    struct spa_audio_info_raw fmt = {.format = SPA_AUDIO_FORMAT_F32,
                                     .rate = b->rate,
                                     .channels = 2,
                                     .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR}};
    const struct spa_pod* params[] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &fmt),
        spa_format_audio_raw_build(&builder, SPA_PARAM_Format, &fmt), properties(b, &builder)};
    return pw_filter_connect(b->filter, PW_FILTER_FLAG_RT_PROCESS | PW_FILTER_FLAG_DRIVER, params,
                             SPA_N_ELEMENTS(params));
}

SPA_EXPORT int pipewire__module_init(struct pw_impl_module* module, const char* args) {
    (void)args;
    struct bridge* b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->context = pw_impl_module_get_context(module);
    atomic_init(&b->disconnected, false);
    b->main_loop = pw_context_get_main_loop(b->context);
    const struct pw_properties* defaults = pw_context_get_properties(b->context);
    b->rate = pw_properties_get_uint32(defaults, "default.clock.rate", 48000);
    b->quantum = pw_properties_get_uint32(defaults, "default.clock.quantum", b->rate / 200);
    // Prefer the output clock. Keep the graph's rate/quantum stable when
    // routing changes. Tunix converts to each subsequent device on open.
    struct tunix_audio_device dev;
    if (!tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_PLAYBACK, &dev)) {
        b->rate = dev.format.rate;
        b->quantum = dev.period;
    }
    uint32_t limit = pw_properties_get_uint32(defaults, "default.clock.quantum-limit", 8192);
    if (!b->rate || !b->quantum || b->quantum > UINT32_MAX / 6 || b->quantum > limit) {
        free(b);
        return -ERANGE;
    }
    // Initial lead covers device startup, the mixer's first three periods,
    // and async graph scheduling. The servo then centers at half capacity.
    b->capacity = 6 * b->quantum;
    for (unsigned i = 0; i < 2; ++i) {
        b->volume[i] = 1.0f;
        atomic_init(&b->gain[i], 1.0f);
    }
    int rc = -ENOMEM;
    b->core = pw_context_connect_self(b->context, NULL, 0);
    if (!b->core)
        goto fail;
    b->rescan = pw_loop_add_event(b->main_loop, rescan, b);
    b->lost = pw_loop_add_event(b->main_loop, device_lost, b);
    if (!b->rescan || !b->lost)
        goto fail;
    pw_context_add_listener(b->context, &b->globals, &context_events, b);
    rc = publish_sink(b);
    if (rc < 0)
        goto fail;
    pw_impl_module_add_listener(module, &b->module_listener, &module_events, b);
    return 0;
fail:
    finish(b);
    return rc;
}
