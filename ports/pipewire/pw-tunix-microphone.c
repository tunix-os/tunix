// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Explicitly publish one native capture grant to this user's local graph.
 * One command, one grant. Exit on the last disconnect, revoke or device
 * loss. Never re-open a microphone or switch inputs behind an active grant.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <tunix/audio.h>

struct source {
    struct pw_main_loop* main;
    struct pw_loop* loop;
    struct pw_stream* stream;
    struct spa_source* input;
    struct tunix_audio_stream* mic;
    unsigned period;
    bool failed, streaming;
};

static void quit(void* data, int signal) {
    (void)signal;
    struct source* s = data;
    pw_main_loop_quit(s->main);
}

static void failure(struct source* s, const char* reason) {
    fprintf(stderr, "pw-tunix-microphone: %s\n", reason);
    s->failed = true;
    quit(s, 0);
}

static void input(void* data, int fd, uint32_t events) {
    struct source* s = data;
    (void)fd;
    if (events & (SPA_IO_ERR | SPA_IO_HUP)) {
        failure(s, "recording ended by the audio service");
        return;
    }
    if (!s->streaming)
        return;
    if (tunix_audio_wait(s->mic, s->period, 0)) {
        if (errno != EAGAIN || tunix_audio_poll_fd(s->mic, s->period) < 0)
            failure(s, "input no longer available");
        return;
    }
    // The stream callbacks share the main loop with this readiness watch.
    // If linked to a higher-priority clock, follow that graph instead.
    if (!pw_stream_is_driving(s->stream))
        pw_loop_update_io(s->loop, s->input, 0);
    else if (pw_stream_trigger_process(s->stream) < 0)
        failure(s, "could not drive graph");
}

static void state(void* data, enum pw_stream_state old, enum pw_stream_state next,
                  const char* error) {
    struct source* s = data;
    if (next == PW_STREAM_STATE_ERROR) {
        failure(s, error ? error : "stream error");
    } else if (old == PW_STREAM_STATE_STREAMING || next == PW_STREAM_STATE_UNCONNECTED) {
        s->streaming = false;
        quit(s, 0);
    } else if (next == PW_STREAM_STATE_STREAMING) {
        s->streaming = true;
        if (tunix_audio_start(s->mic) || pw_loop_update_io(s->loop, s->input, SPA_IO_IN) < 0)
            failure(s, "cannot start capture");
    }
}

static void process(void* data) {
    struct source* s = data;
    if (!s->streaming)
        return;
    struct pw_buffer* buffer = pw_stream_dequeue_buffer(s->stream);
    if (!buffer)
        return;
    struct spa_buffer* buf = buffer->buffer;
    if (!buf->n_datas || !buf->datas[0].data || !buf->datas[0].chunk) {
        pw_stream_return_buffer(s->stream, buffer);
        failure(s, "invalid graph buffer");
        return;
    }

    const uint32_t stride = 2 * sizeof(float);
    struct spa_data* out = buf->datas;
    uint32_t frames = SPA_MIN(s->period, out->maxsize / stride);
    if (buffer->requested && buffer->requested < frames)
        frames = buffer->requested;
    uint32_t copied = 0;
    while (copied < frames) {
        void* pcm;
        uint32_t n = frames - copied;
        if (tunix_audio_begin(s->mic, &pcm, &n)) {
            if (errno != EAGAIN)
                failure(s, "input disconnected");
            break;
        }
        memcpy((char*)out->data + copied * stride, pcm, n * stride);
        if (tunix_audio_commit(s->mic, n)) {
            failure(s, "input disconnected");
            break;
        }
        copied += n;
    }
    if (s->failed) {
        pw_stream_return_buffer(s->stream, buffer);
        return;
    }
    out->chunk->offset = 0;
    out->chunk->size = copied * stride;
    out->chunk->stride = stride;
    buffer->size = copied;
    if (pw_stream_queue_buffer(s->stream, buffer) < 0)
        failure(s, "could not queue audio");
}

static const struct pw_stream_events callbacks = {PW_VERSION_STREAM_EVENTS, .state_changed = state,
                                                  .process = process};

static int share(struct source* s, const struct tunix_audio_config* config) {
    s->main = pw_main_loop_new(NULL);
    if (!s->main)
        return 1;
    s->loop = pw_main_loop_get_loop(s->main);
    s->period = config->period;
    int fd = tunix_audio_poll_fd(s->mic, s->period);
    if (fd < 0 || !(s->input = pw_loop_add_io(s->loop, fd, 0, false, input, s)) ||
        !pw_loop_add_signal(s->loop, SIGINT, quit, s) ||
        !pw_loop_add_signal(s->loop, SIGTERM, quit, s))
        return 1;
    struct pw_properties* p =
        pw_properties_new(PW_KEY_NODE_NAME, "tunix.shared-input", PW_KEY_MEDIA_CLASS,
                          "Audio/Source", PW_KEY_NODE_DESCRIPTION, "Tunix shared microphone",
                          PW_KEY_PRIORITY_DRIVER, "24000", PW_KEY_PRIORITY_SESSION, "1000",
                          PW_KEY_NODE_AUTOCONNECT, "false", PW_KEY_NODE_VIRTUAL, "true", NULL);
    if (!p)
        return 1;
    pw_properties_setf(p, PW_KEY_NODE_FORCE_RATE, "%u", config->format.rate);
    pw_properties_setf(p, PW_KEY_NODE_FORCE_QUANTUM, "%u", config->period);
    s->stream = pw_stream_new_simple(s->loop, "Tunix shared microphone", p, &callbacks, s);
    if (!s->stream)
        return 1;
    uint8_t buffer[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    struct spa_audio_info_raw fmt = {.format = SPA_AUDIO_FORMAT_F32,
                                     .channels = 2,
                                     .position = {SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR},
                                     .rate = config->format.rate};
    const struct spa_pod* param = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &fmt);
    if (pw_stream_connect(s->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DRIVER, &param, 1) < 0)
        return 1;
    return pw_main_loop_run(s->main) < 0 || s->failed;
}

int main(int argc, char** argv) {
    if (argc != 2 || strcmp(argv[1], "--share")) {
        fprintf(stderr,
                "Usage: pw-tunix-microphone --share\n"
                "Share the microphone with ALL clients of this PipeWire session until the last "
                "disconnect or Ctrl+C.\n");
        return argc == 2 && !strcmp(argv[1], "--help") ? 0 : 2;
    }
    struct source s = {0};
    struct tunix_audio_device device;
    if (tunix_audio_get_device((struct tunix_audio_endpoint){0}, TU_AUDIO_CAPTURE, &device)) {
        perror("Tunix microphone");
        return 1;
    }
    struct tunix_audio_config config = {.endpoint = device.endpoint,
                                        .direction = TU_AUDIO_CAPTURE,
                                        .format = {device.format.rate, 2, TU_AUDIO_F32, 3},
                                        .name = "PipeWire microphone sharing"};
    fprintf(stderr, "Requesting microphone access for ALL clients of this PipeWire session. "
                    "Press Ctrl+C to stop.\n");
    if (tunix_audio_open(&config, &s.mic)) {
        perror("Microphone sharing");
        return 1;
    }
    pw_init(&argc, &argv);
    int result = share(&s, &config);
    if (s.stream)
        pw_stream_destroy(s.stream);
    if (s.input)
        pw_loop_destroy_source(s.loop, s.input);
    if (s.main)
        pw_main_loop_destroy(s.main);
    pw_deinit();
    tunix_audio_close(s.mic);
    return result;
}
