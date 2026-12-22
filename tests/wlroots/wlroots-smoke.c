// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <drm_fourcc.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_shm.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "nested.h"

static bool red_pixel(struct wlr_buffer* buffer) {
    void* data;
    uint32_t format;
    size_t stride;
    if (!buffer || !wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data,
                                                     &format, &stride))
        return false;
    uint32_t pixel;
    memcpy(&pixel, (char*)data + stride * 32 + 32 * sizeof(pixel), sizeof(pixel));
    wlr_buffer_end_data_ptr_access(buffer);
    return (format == DRM_FORMAT_XRGB8888 || format == DRM_FORMAT_ARGB8888) &&
           (pixel & 0x00ffffff) == 0x00ff0000;
}

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    (void)version;
    if (!strcmp(interface, wl_shm_interface.name))
        *(struct wl_shm**)data = wl_registry_bind(registry, name, &wl_shm_interface, 1);
}

static void registry_remove(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static bool pixman_damage(struct wlr_renderer* renderer, struct wlr_buffer* buffer, int fd) {
    struct wlr_texture* texture = wlr_texture_from_buffer(renderer, buffer);
    if (!texture)
        return false;
    uint32_t pixels[2];
    const struct wlr_texture_read_pixels_options readback = {
        .data = pixels,
        .format = DRM_FORMAT_XRGB8888,
        .stride = sizeof(pixels),
        .src_box = {0, 0, 2, 1},
    };
    const uint32_t green[] = {0x0000ff00, 0x0000ff00};
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, 0, 0, 1, 1);
    const bool updated = pwrite(fd, green, sizeof(green), 0) == sizeof(green) &&
                         wlr_texture_update_from_buffer(texture, buffer, &damage) &&
                         wlr_texture_read_pixels(texture, &readback) &&
                         (pixels[0] & 0xffffff) == green[0] && (pixels[1] & 0xffffff) == 0x00ff0000;
    pixman_region32_fini(&damage);
    wlr_texture_destroy(texture);
    return updated;
}

static bool client_shm(struct wl_display* server, struct wl_event_loop* loop,
                       struct wlr_renderer* renderer) {
    const struct wl_registry_listener listener = {registry_global, registry_remove};
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair))
        return false;
    struct wl_client* peer = wl_client_create(server, pair[0]);
    struct wl_display* client = wl_display_connect_to_fd(pair[1]);
    if (!peer || !client)
        return false;
    struct wl_shm* shm = NULL;
    struct wl_registry* registry = wl_display_get_registry(client);
    bool pass = false;
    if (!registry || wl_registry_add_listener(registry, &listener, &shm) ||
        wl_display_flush(client) < 0 || wl_event_loop_dispatch(loop, 1000))
        goto done;

    wl_display_flush_clients(server);
    if (wl_display_dispatch(client) < 0 || !shm)
        goto done;
    char path[] = "/tmp/wlroots-shm-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        goto done;
    unlink(path);

    enum { width = 64, stride = width * 4 };

    uint32_t row[width];
    for (unsigned i = 0; i < width; ++i)
        row[i] = 0x00ff0000;
    for (unsigned i = 0; i < width; ++i) {
        row[5] = 0x00ff0000 + i;
        row[6] = 0x00ff0100 + i;
        if (write(fd, row, sizeof(row)) != sizeof(row)) {
            close(fd);
            goto done;
        }
    }
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, stride * width);
    struct wl_buffer* handle =
        wl_shm_pool_create_buffer(pool, 0, width, width, stride, WL_SHM_FORMAT_XRGB8888);
    if (wl_display_flush(client) >= 0 && !wl_event_loop_dispatch(loop, 1000)) {
        struct wl_resource* resource =
            wl_client_get_object(peer, wl_proxy_get_id((struct wl_proxy*)handle));
        struct wlr_buffer* buffer = resource ? wlr_buffer_try_from_resource(resource) : NULL;
        if (buffer) {
            void* pixels;
            uint32_t format;
            size_t pitch;
            const pixman_box32_t small = {5, 3, 7, 5};
            const pixman_box32_t crossing = {5, 15, 7, 17};
            const pixman_box32_t outside = {width - 1, 0, width + 1, 1};
            uint32_t patch[4];
            pass = red_pixel(buffer) && pixman_damage(renderer, buffer, fd) &&
                   !ftruncate(fd, stride * 16) &&
                   wlr_tunix_shm_copy_rect(buffer, &outside, patch) == EINVAL &&
                   !wlr_tunix_shm_copy_rect(buffer, &small, patch) && patch[0] == 0x00ff0003 &&
                   patch[1] == 0x00ff0103 && patch[2] == 0x00ff0004 && patch[3] == 0x00ff0104 &&
                   wlr_tunix_shm_copy_rect(buffer, &crossing, patch) == EFAULT;
            if (pass && wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                                         &pixels, &format, &pitch)) {
                wlr_buffer_end_data_ptr_access(buffer);
                pass = false;
            }
            wlr_buffer_unlock(buffer);
        }
    }
    close(fd);
    wl_buffer_destroy(handle);
    wl_shm_pool_destroy(pool);
done:
    if (shm)
        wl_shm_destroy(shm);
    if (registry)
        wl_registry_destroy(registry);
    wl_display_disconnect(client);
    wl_display_destroy_clients(server);
    return pass;
}

int main(void) {
    struct wl_display* display = wl_display_create();
    if (!display)
        return 1;
    struct wl_event_loop* loop = wl_display_get_event_loop(display);
    struct wlr_backend* backend = wlr_headless_backend_create(loop);
    struct wlr_renderer* renderer = wlr_pixman_renderer_create();
    struct wlr_allocator* allocator =
        backend && renderer ? wlr_allocator_autocreate(backend, renderer) : NULL;
    struct wlr_output* output = allocator ? wlr_headless_add_output(backend, 128, 96) : NULL;
    struct wlr_scene* scene = wlr_scene_create();
    bool pass = false;
    if (output && scene && wlr_renderer_init_wl_display(renderer, display) &&
        wlr_compositor_create(display, 5, renderer) && wlr_xdg_shell_create(display, 2) &&
        wlr_backend_start(backend) && wlr_output_init_render(output, allocator, renderer)) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, true);
        wlr_output_state_set_render_format(&state, DRM_FORMAT_XRGB8888);
        bool enabled = wlr_output_commit_state(output, &state);
        wlr_output_state_finish(&state);
        struct wlr_scene_output* target = enabled ? wlr_scene_output_create(scene, output) : NULL;
        const float red[4] = {1, 0, 0, 1};
        if (target && wlr_scene_rect_create(&scene->tree, 64, 64, red)) {
            wlr_output_state_init(&state);
            pass = wlr_scene_output_build_state(target, &state, NULL) && red_pixel(state.buffer) &&
                   wlr_output_commit_state(output, &state);
            wlr_output_state_finish(&state);
        }
    }
    pass = pass && client_shm(display, loop, renderer);
    if (scene)
        wlr_scene_node_destroy(&scene->tree.node);
    if (backend)
        wlr_backend_destroy(backend);
    if (allocator)
        wlr_allocator_destroy(allocator);
    wl_display_destroy(display);
    if (renderer)
        wlr_renderer_destroy(renderer);
    if (pass) {
        puts("wlroots Pixman scene and headless output passed");
        nested_outputs();
    }
    return !pass;
}
