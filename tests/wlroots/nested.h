// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <wlr/backend/wayland.h>

static void require_nested(bool pass, const char* operation) {
    if (!pass) {
        fprintf(stderr, "wlroots nested: %s: %s\n", operation, strerror(errno));
        exit(1);
    }
}

static bool pixel_is(const char* path, unsigned x, unsigned y, uint32_t color) {
    FILE* file = fopen(path, "rb");
    if (!file)
        return false;
    unsigned width, height;
    unsigned char pixel[3];
    const bool pass =
        fscanf(file, "P6\n%u %u\n255", &width, &height) == 2 && x < width && y < height &&
        fgetc(file) == '\n' && !fseek(file, (y * width + x) * 3, SEEK_CUR) &&
        fread(pixel, 1, sizeof(pixel), file) == sizeof(pixel) && pixel[0] == (color >> 16) &&
        pixel[1] == ((color >> 8) & 255) && pixel[2] == (color & 255);
    fclose(file);
    return pass;
}

static bool wait_pixels(struct wl_event_loop* loop, const char* path, uint32_t outer) {
    for (unsigned i = 0; i < 150; ++i) {
        // Both child outputs are visible, with the second covering part of the first.
        if (pixel_is(path, 12, 12, 0xff0000) && pixel_is(path, 48, 48, 0x0000ff) &&
            pixel_is(path, 80, 20, outer))
            return true;
        if (wl_event_loop_dispatch(loop, 20) < 0)
            return false;
    }
    return false;
}

static bool mode(struct wlr_output* output, unsigned width, unsigned height) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_state_set_custom_mode(&state, width, height, 0);
    const bool success = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return success;
}

static bool frame_scene(struct wlr_scene_output* scene, struct wlr_output* output) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    const bool success = wlr_scene_output_build_state(scene, &state, NULL) &&
                         wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return success;
}

static void nested_outputs(void) {
    char runtime[] = "/tmp/wlroots-nested-XXXXXX";
    require_nested(mkdtemp(runtime) && !setenv("XDG_RUNTIME_DIR", runtime, 1) &&
                       !setenv("WAYLAND_DISPLAY", "parent", 1),
                   "private parent socket");
    char capture[128], socket[128], lock[128];
    snprintf(capture, sizeof(capture), "%s/capture", runtime);
    snprintf(socket, sizeof(socket), "%s/parent", runtime);
    snprintf(lock, sizeof(lock), "%s/parent.lock", runtime);
    const pid_t parent = fork();
    require_nested(parent >= 0, "fork parent compositor");
    if (!parent) {
        execl("/usr/bin/twc", "twc", "--socket", "parent", "--size", "320x240", "--capture",
              capture, NULL);
        _exit(127);
    }
    struct stat status;
    for (unsigned i = 0; i < 150 && stat(socket, &status); ++i) {
        const struct timespec delay = {0, 20000000};
        nanosleep(&delay, NULL);
    }

    struct wl_display* server = wl_display_create();
    struct wl_event_loop* loop = server ? wl_display_get_event_loop(server) : NULL;
    struct wlr_backend* backend = loop ? wlr_wl_backend_create(loop, NULL) : NULL;
    struct wlr_renderer* renderer = wlr_pixman_renderer_create();
    struct wlr_allocator* allocator =
        backend && renderer ? wlr_allocator_autocreate(backend, renderer) : NULL;
    require_nested(allocator && wlr_backend_start(backend), "nested Wayland and Pixman startup");

    struct wlr_output* outputs[2];
    struct wlr_scene* scenes[2];
    struct wlr_scene_output* targets[2];
    const float colors[2][4] = {{1, 0, 0, 1}, {0, 0, 1, 1}};
    for (unsigned i = 0; i < 2; ++i) {
        outputs[i] = wlr_wl_output_create(backend);
        scenes[i] = wlr_scene_create();
        require_nested(outputs[i] && scenes[i] &&
                           wlr_output_init_render(outputs[i], allocator, renderer) &&
                           mode(outputs[i], 96, 64),
                       "configure nested output");
        targets[i] = wlr_scene_output_create(scenes[i], outputs[i]);
        require_nested(targets[i] && wlr_scene_rect_create(&scenes[i]->tree, 96, 64, colors[i]) &&
                           frame_scene(targets[i], outputs[i]),
                       "compose nested output");
    }
    require_nested(wait_pixels(loop, capture, 0xff0000), "two nested outputs reached the parent");
    require_nested(mode(outputs[0], 64, 64) && frame_scene(targets[0], outputs[0]) &&
                       wait_pixels(loop, capture, 0x182030),
                   "nested resize hides retired pixels and preserves peer");

    for (unsigned i = 0; i < 2; ++i)
        wlr_scene_node_destroy(&scenes[i]->tree.node);
    wlr_backend_destroy(backend);
    wlr_allocator_destroy(allocator);
    wl_display_destroy(server);
    wlr_renderer_destroy(renderer);
    int exit_status;
    require_nested(!kill(parent, SIGTERM) && waitpid(parent, &exit_status, 0) == parent &&
                       WIFEXITED(exit_status) && !WEXITSTATUS(exit_status),
                   "retire parent compositor");
    unlink(capture);
    unlink(socket);
    unlink(lock);
    rmdir(runtime);
    puts("wlroots nested outputs and independent resize passed");
}
