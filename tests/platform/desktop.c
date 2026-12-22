// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* TVVT integration for the platform probe. The application supervises the
 * worker and owns the xdg_toplevel. The worker only gets the pixel file. */
#include "xdg-shell-client.h"
#include "presentation.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-client.h>

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            fprintf(stderr, "platform failure wayland line=%d condition=%s\n", __LINE__,           \
                    #condition);                                                                   \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static struct wl_display* display;
static struct wl_compositor* compositor;
static struct wl_shm* memory;
static struct xdg_wm_base* shell;
static struct wl_surface* surface;
static struct xdg_surface* role;
static struct xdg_toplevel* top;
static struct wl_buffer* buffers[slots];
static int configured, closing, submitted[slots];
static unsigned frames;

static void announce(void* data, struct wl_registry* registry, uint32_t name, const char* interface,
                     uint32_t version) {
    (void)data;
    (void)version;
    if (!strcmp(interface, wl_compositor_interface.name))
        compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    else if (!strcmp(interface, wl_shm_interface.name))
        memory = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    else if (!strcmp(interface, xdg_wm_base_interface.name))
        shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
}

static void disappear(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static void ping(void* data, struct xdg_wm_base* base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static void configure(void* data, struct xdg_surface* window, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(window, serial);
    configured = 1;
}

static void resize(void* data, struct xdg_toplevel* window, int32_t w, int32_t h,
                   struct wl_array* states) {
    // This probe has a fixed-size tile, so decline proposed normal sizes.
    (void)data;
    (void)window;
    (void)w;
    (void)h;
    (void)states;
}

static void close_window(void* data, struct xdg_toplevel* window) {
    (void)data;
    (void)window;
    closing = 1;
}

static void release(void* data, struct wl_buffer* buffer) {
    (void)buffer;
    *(int*)data = 0;
}

static void presented(void* data, struct wl_callback* frame, uint32_t time) {
    (void)data;
    (void)time;
    wl_callback_destroy(frame);
    ++frames;
}

static void dispatch(void) {
    REQUIRE(wl_display_dispatch(display) >= 0);
    // A close request may share the final callback's dispatch batch.
    REQUIRE(!closing || frames + 1 >= tile_frames);
}

static void connect_display(int fd) {
    static const struct wl_registry_listener globals = {announce, disappear};
    static const struct xdg_wm_base_listener pings = {ping};
    static const struct xdg_surface_listener configs = {configure};
    static const struct xdg_toplevel_listener requests = {.configure = resize,
                                                          .close = close_window};
    static const struct wl_buffer_listener releases = {release};

    display = wl_display_connect(NULL);
    REQUIRE(display);
    struct wl_registry* registry = wl_display_get_registry(display);
    REQUIRE(registry && !wl_registry_add_listener(registry, &globals, NULL));
    REQUIRE(wl_display_roundtrip(display) >= 0 && compositor && memory && shell);
    wl_registry_destroy(registry);
    REQUIRE(!xdg_wm_base_add_listener(shell, &pings, NULL));
    surface = wl_compositor_create_surface(compositor);
    REQUIRE(surface);
    role = xdg_wm_base_get_xdg_surface(shell, surface);
    REQUIRE(role && !xdg_surface_add_listener(role, &configs, NULL));
    top = xdg_surface_get_toplevel(role);
    REQUIRE(top && !xdg_toplevel_add_listener(top, &requests, NULL));
    xdg_toplevel_set_title(top, "Tunix platform probe");
    xdg_toplevel_set_app_id(top, "platform-probe");
    xdg_toplevel_set_min_size(top, tile_width, tile_height);
    xdg_toplevel_set_max_size(top, tile_width, tile_height);
    wl_surface_commit(surface);
    while (!configured)
        dispatch();

    struct wl_shm_pool* pool = wl_shm_create_pool(memory, fd, pool_bytes);
    REQUIRE(pool);
    for (unsigned i = 0; i < slots; ++i) {
        buffers[i] = wl_shm_pool_create_buffer(pool, i * tile_bytes, tile_width, tile_height,
                                               tile_width * 4, WL_SHM_FORMAT_XRGB8888);
        REQUIRE(buffers[i] && !wl_buffer_add_listener(buffers[i], &releases, submitted + i));
    }
    wl_shm_pool_destroy(pool);
}

// A frame callback allows the next update. Only release authorizes reuse
// of a slot, even if the compositor has already sent the callback.
static void prepare(unsigned slot) {
    while (submitted[slot])
        dispatch();
}

static void submit(unsigned slot) {
    static const struct wl_callback_listener done = {presented};
    struct wl_callback* cb = wl_surface_frame(surface);
    REQUIRE(cb && !wl_callback_add_listener(cb, &done, NULL));
    unsigned before = frames;
    submitted[slot] = 1;
    wl_surface_attach(surface, buffers[slot], 0, 0);
    wl_surface_damage(surface, 0, 0, tile_width, tile_height);
    wl_surface_commit(surface);
    while (frames == before)
        dispatch();
}

static void disconnect_display(void) {
    REQUIRE(frames == tile_frames);
    // The host sends Alt+F4 once it has observed the final stripe. Holding
    // that frame after timing avoids a race with slow host screenshots.
    alarm(30);
    while (!closing)
        dispatch();
    alarm(0);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(role);
    wl_surface_destroy(surface);
    for (unsigned i = 0; i < slots; ++i)
        wl_buffer_destroy(buffers[i]);
    xdg_wm_base_destroy(shell);
    wl_shm_destroy(memory);
    wl_compositor_destroy(compositor);
    REQUIRE(wl_display_roundtrip(display) >= 0);
    wl_display_disconnect(display);
    printf("platform desktop callbacks=%u\n", frames);
}

const struct presentation platform_surface = {connect_display, prepare, submit, disconnect_display};
