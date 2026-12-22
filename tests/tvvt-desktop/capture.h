// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A public client. The host drives actual USB keys for consent and lock.
// Leave the source handle alive only until create_session, then discard it.
#include <dirent.h>
#include <tunix/capture.h>
#include "ext-image-capture-source-v1.h"
#include "ext-image-copy-capture-v1.h"

struct Recorder {
    struct wl_display* display;
    struct wl_shm* shm;
    struct wl_output *output, *second;
    uint32_t second_name;
    struct ext_output_image_capture_source_manager_v1* source;
    struct ext_image_copy_capture_manager_v1* manager;
    struct ext_image_copy_capture_session_v1* session;
    unsigned width, height;
    bool xrgb, constraints, stopped, ready, transformed, damaged, timed;
    unsigned failure;
};

static void bind_recorder(void* arg, struct wl_registry* registry, uint32_t id, const char* name,
                          uint32_t version) {
    (void)version;
    struct Recorder* r = arg;
    if (!strcmp(name, "wl_output")) {
        if (!r->output)
            r->output = wl_registry_bind(registry, id, &wl_output_interface, 1);
        else if (!r->second) {
            r->second_name = id;
            r->second = wl_registry_bind(registry, id, &wl_output_interface, 1);
        }
    } else if (!strcmp(name, "wl_shm"))
        r->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    else if (!strcmp(name, "ext_output_image_capture_source_manager_v1"))
        r->source = wl_registry_bind(registry, id,
                                     &ext_output_image_capture_source_manager_v1_interface, 1);
    else if (!strcmp(name, "ext_image_copy_capture_manager_v1"))
        r->manager =
            wl_registry_bind(registry, id, &ext_image_copy_capture_manager_v1_interface, 1);
    else
        CHECK(strcmp(name, "tvvt_shell_v1"));
}

static void removed_recorder(void* arg, struct wl_registry* registry, uint32_t name) {
    (void)registry;
    struct Recorder* r = arg;
    if (r->second && name == r->second_name) {
        wl_output_destroy(r->second);
        r->second = NULL;
    }
}

static void capture_size(void* arg, struct ext_image_copy_capture_session_v1* s, uint32_t width,
                         uint32_t height) {
    (void)s;
    struct Recorder* r = arg;
    r->width = width;
    r->height = height;
}

static void capture_format(void* arg, struct ext_image_copy_capture_session_v1* s,
                           uint32_t format) {
    (void)s;
    struct Recorder* r = arg;
    r->xrgb |= format == WL_SHM_FORMAT_XRGB8888;
}

static void capture_done(void* arg, struct ext_image_copy_capture_session_v1* s) {
    (void)s;
    struct Recorder* r = arg;
    r->constraints = true;
}

static void capture_stopped(void* arg, struct ext_image_copy_capture_session_v1* s) {
    (void)s;
    struct Recorder* r = arg;
    r->stopped = true;
}

static void frame_transform(void* arg, struct ext_image_copy_capture_frame_v1* f,
                            uint32_t transform) {
    (void)f;
    struct Recorder* r = arg;
    r->transformed = transform == WL_OUTPUT_TRANSFORM_NORMAL;
}

static void frame_damage(void* arg, struct ext_image_copy_capture_frame_v1* f, int32_t x, int32_t y,
                         int32_t width, int32_t height) {
    (void)f;
    struct Recorder* r = arg;
    CHECK(x >= 0 && y >= 0 && width > 0 && height > 0 && x + width <= (int)r->width &&
          y + height <= (int)r->height);
    r->damaged = true;
}

static void frame_time(void* arg, struct ext_image_copy_capture_frame_v1* f, uint32_t hi,
                       uint32_t lo, uint32_t ns) {
    (void)f;
    struct Recorder* r = arg;
    r->timed = (hi || lo || ns) && ns < 1000000000;
}

static void frame_ready(void* arg, struct ext_image_copy_capture_frame_v1* f) {
    (void)f;
    struct Recorder* r = arg;
    CHECK(r->transformed && r->damaged && r->timed);
    r->ready = true;
}

static void frame_failed(void* arg, struct ext_image_copy_capture_frame_v1* f, uint32_t reason) {
    (void)f;
    struct Recorder* r = arg;
    r->failure = reason + 1;
}

static void record(struct Recorder* r, const char* mode, unsigned frames, bool cursors,
                   bool second) {
    static const struct ext_image_copy_capture_session_v1_listener session_ops = {
        .buffer_size = capture_size,
        .shm_format = capture_format,
        .done = capture_done,
        .stopped = capture_stopped,
    };
    static const struct ext_image_copy_capture_frame_v1_listener frame_ops = {
        .transform = frame_transform,
        .damage = frame_damage,
        .presentation_time = frame_time,
        .ready = frame_ready,
        .failed = frame_failed,
    };
    struct ext_image_capture_source_v1* src =
        ext_output_image_capture_source_manager_v1_create_source(r->source,
                                                                 second ? r->second : r->output);
    r->stopped = r->constraints = r->xrgb = false;
    r->session = ext_image_copy_capture_manager_v1_create_session(
        r->manager, src, cursors ? EXT_IMAGE_COPY_CAPTURE_MANAGER_V1_OPTIONS_PAINT_CURSORS : 0);
    ext_image_copy_capture_session_v1_add_listener(r->session, &session_ops, r);
    ext_image_capture_source_v1_destroy(src);
    CHECK(wl_display_roundtrip(r->display) >= 0);
    CHECK(r->constraints && r->width && r->height && r->xrgb && !r->stopped);
    unsigned pitch = r->width + 7;
    size_t bytes = sizeof(uint32_t) * (pitch * r->height + 1);
    int fd = tunix_shm_create((bytes + 4095) & ~(size_t)4095, O_CLOEXEC);
    CHECK(fd >= 0);
    uint32_t* base = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(base != MAP_FAILED);
    struct wl_shm_pool* pool = wl_shm_create_pool(r->shm, fd, bytes);
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 4, r->width, r->height, pitch * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    fprintf(stderr, "capture request %s %ux%u\n", mode, r->width, r->height);
    for (unsigned i = 0; i < frames || (!frames && i == 0); i++) {
        r->ready = r->transformed = r->damaged = r->timed = false;
        r->failure = 0;
        memset(base, 0xa5, bytes);
        struct ext_image_copy_capture_frame_v1* frame =
            ext_image_copy_capture_session_v1_create_frame(r->session);
        ext_image_copy_capture_frame_v1_add_listener(frame, &frame_ops, r);
        ext_image_copy_capture_frame_v1_attach_buffer(frame, buffer);
        ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, r->width, r->height);
        ext_image_copy_capture_frame_v1_capture(frame);
        while (!r->stopped && !r->failure && !r->ready)
            CHECK(wl_display_dispatch(r->display) >= 0);
        if (r->failure)
            fprintf(stderr, "capture failure %s reason=%u\n", mode, r->failure - 1);
        CHECK(r->ready == !!frames);
        CHECK(*base == 0xa5a5a5a5);
        unsigned bright = 0;
        for (size_t y = 0; y < r->height; ++y) {
            uint32_t* row = base + 1 + y * pitch;
            for (size_t x = frames ? r->width : 0; x < pitch; ++x)
                CHECK(row[x] == 0xa5a5a5a5);
            if (frames)
                for (size_t x = 0; x < r->width; x++)
                    bright += row[x] != 0xa5a5a5a5 && (row[x] & 255) >= 150;
        }
        CHECK(!frames || bright > 32);
        ext_image_copy_capture_frame_v1_destroy(frame);
        if (frames > 1) {
            fprintf(stderr, "captured %s frame %u\n", mode, i + 1);
            usleep(125000);
        }
    }
    fprintf(stderr, "capture waiting %s\n", mode);
    while (!r->stopped)
        CHECK(wl_display_dispatch(r->display) >= 0);
    wl_buffer_destroy(buffer);
    ext_image_copy_capture_session_v1_destroy(r->session);
    CHECK(!munmap(base, bytes));
    fprintf(stderr, "capture stopped %s\n", mode);
}

static int capture_test(bool unplug) {
    struct Recorder r = {0};
    static const struct wl_registry_listener globals = {bind_recorder, removed_recorder};
    r.display = wl_display_connect(NULL);
    CHECK(r.display);
    struct tunix_capture_source id = {.provider = 1,
                                      .revision = 1,
                                      .output = 1,
                                      .width = 1,
                                      .height = 1,
                                      .pid = getpid(),
                                      .uid = getuid()};
    CHECK(tunix_capture_grant(wl_display_get_fd(r.display), &id) == -1 && errno == EPERM);
    CHECK(tunix_capture_deliver(wl_display_get_fd(r.display), &id) == -1 && errno == EPERM);
    struct wl_registry* registry = wl_display_get_registry(r.display);
    wl_registry_add_listener(registry, &globals, &r);
    CHECK(wl_display_roundtrip(r.display) >= 0 && r.shm && r.output && r.second && r.manager &&
          r.source);
    record(&r, "deny", 0, false, false);
    record(&r, "still", 1, false, true);
    record(&r, "stream", 3, true, false);
    if (unplug) {
        const uint32_t original = r.second_name;
        record(&r, "unplug", 1, false, true);
        while (!r.second || r.second_name == original)
            CHECK(wl_display_dispatch(r.display) >= 0);
        CHECK(wl_display_roundtrip(r.display) >= 0);
    }
    record(&r, "rotate", 1, false, false);
    record(&r, "lock", 2, false, true);
    wl_display_disconnect(r.display);
    fprintf(stderr, "capture qualified\n");
    return 0;
}
