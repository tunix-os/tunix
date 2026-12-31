// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

// A private, headless Wayland connection exercises the real EGL window path
// even on a render-only provider. It needs no seat, shell, or display grant.
#include "buffer-server.h"
#include <wayland-client.h>
#include <wayland-egl.h>
#include <wayland-server.h>

struct sink {
    struct screen* screen;
    uint64_t provider;
    uint32_t layouts;
    struct wl_resource* attached;
    struct wl_resource* retained;
    struct wl_listener disconnected;
    unsigned commits;
    int error;
};

static void destroy_resource(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void release_leaf(struct wl_resource* buffer) {
    close((int)(intptr_t)wl_resource_get_user_data(buffer));
}

static void create_buffer(struct wl_client* client, struct wl_resource* manager, uint32_t id,
                          int fd) {
    (void)manager;
    static const struct wl_buffer_interface ops = {.destroy = destroy_resource};
    struct wl_resource* buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!buffer) {
        close(fd);
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(buffer, &ops, (void*)(intptr_t)fd, release_leaf);
}

static void bind_manager(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct tunix_buffer_manager_v1_interface ops = {.create_buffer = create_buffer,
                                                                 .destroy = destroy_resource};
    struct sink* sink = data;
    const uint64_t provider = sink->provider;
    struct wl_resource* resource =
        wl_resource_create(client, &tunix_buffer_manager_v1_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &ops, sink, NULL);
    tunix_buffer_manager_v1_send_device(resource, provider >> 32, (uint32_t)provider,
                                        sink->layouts);
}

static void attach(struct wl_client* client, struct wl_resource* resource,
                   struct wl_resource* buffer, int32_t x, int32_t y) {
    (void)client;
    struct sink* sink = wl_resource_get_user_data(resource);
    sink->error |= !buffer || x || y;
    sink->attached = buffer;
}

static void damage(struct wl_client* client, struct wl_resource* resource, int32_t x, int32_t y,
                   int32_t w, int32_t h) {
    (void)client;
    struct sink* sink = wl_resource_get_user_data(resource);
    sink->error |= x || y || w != width || h != height;
}

static void commit(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    struct sink* sink = wl_resource_get_user_data(resource);
    if (!sink->screen || !sink->attached) {
        sink->error = 1;
        return;
    }
    // Hold the first commit across a redraw. Sample both *after* the second
    // commit, newest first. Premature reuse would show blue in both buffers.
    sink->commits++;
    if (!sink->retained) {
        sink->retained = sink->attached;
    } else {
        const int current = (int)(intptr_t)wl_resource_get_user_data(sink->attached);
        const int earlier = (int)(intptr_t)wl_resource_get_user_data(sink->retained);
        sink->error |= sample(sink->screen, current, sink->layouts, 2);
        wl_buffer_send_release(sink->attached);
        sink->error |= sample(sink->screen, earlier, sink->layouts, 1);
        wl_buffer_send_release(sink->retained);
        sink->retained = NULL;
    }
    sink->attached = NULL;
}

static void create_surface(struct wl_client* client, struct wl_resource* compositor, uint32_t id) {
    static const struct wl_surface_interface ops = {
        .destroy = destroy_resource, .attach = attach, .damage = damage, .commit = commit};
    struct wl_resource* surface = wl_resource_create(client, &wl_surface_interface, 1, id);
    if (!surface) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(surface, &ops, wl_resource_get_user_data(compositor), NULL);
}

static void bind_compositor(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct wl_compositor_interface ops = {.create_surface = create_surface};
    struct wl_resource* resource =
        wl_resource_create(client, &wl_compositor_interface, version, id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &ops, data, NULL);
}

static void stop(struct wl_listener* listener, void* data) {
    (void)listener;
    wl_display_terminate(wl_client_get_display(data));
}

static int receive_frames(struct screen* screen, int fd, uint64_t provider, uint32_t layouts) {
    struct sink sink = {
        .screen = screen, .provider = provider, .layouts = layouts, .disconnected.notify = stop};
    struct wl_display* display = wl_display_create();
    CHECK(display &&
          wl_global_create(display, &wl_compositor_interface, 1, &sink, bind_compositor));
    CHECK(wl_global_create(display, &tunix_buffer_manager_v1_interface, 2, &sink, bind_manager));
    struct wl_client* client = wl_client_create(display, fd);
    CHECK(client);
    wl_client_add_destroy_listener(client, &sink.disconnected);
    wl_display_run(display);
    wl_display_destroy(display);
    CHECK(sink.commits == (screen ? 4u : 0u) && !sink.retained && !sink.error);
    return 0;
}

// Use a fresh Wayland connection and EGL display for each negotiation. A
// stale incarnation or an incompatible mask must fail before the first swap.
static int reject_feedback(uint64_t provider, uint32_t layouts) {
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        struct wl_display* display = wl_display_connect_to_fd(pair[1]);
        CHECK(display);
        EGLDisplay egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
        CHECK(egl && !eglInitialize(egl, NULL, NULL) && eglGetError() == EGL_NOT_INITIALIZED);
        CHECK(!tunix_render_selected());
        wl_display_disconnect(display);
        _exit(0);
    }
    close(pair[1]);
    CHECK(!receive_frames(NULL, pair[0], provider, layouts));
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status);
    return 0;
}

static void global(void* data, struct wl_registry* registry, uint32_t name, const char* interface,
                   uint32_t version) {
    (void)version;
    if (!strcmp(interface, wl_compositor_interface.name))
        *(struct wl_compositor**)data =
            wl_registry_bind(registry, name, &wl_compositor_interface, 1);
}

static int send_frames(int fd, uint64_t provider, uint64_t layout) {
    struct wl_display* display = wl_display_connect_to_fd(fd);
    CHECK(display);
    struct wl_registry* registry = wl_display_get_registry(display);
    static const struct wl_registry_listener events = {.global = global};
    struct wl_compositor* compositor = NULL;
    CHECK(registry && !wl_registry_add_listener(registry, &events, &compositor));
    CHECK(wl_display_roundtrip(display) >= 0 && compositor);

    // Wayland must use compositor feedback even when the calling thread
    // previously selected another provider for its surfaceless display.
    tunix_render_select(UINT64_MAX);
    EGLDisplay egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, NULL);
    CHECK(egl && eglInitialize(egl, NULL, NULL));
    CHECK(tunix_render_selected() == UINT64_MAX);
    struct tunix_render_provider info;
    CHECK(eglQueryTunixRendererTUNIX(egl, &info) && info.provider == provider &&
          (info.exports & layout));
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT,
                            EGL_SURFACE_TYPE,
                            EGL_WINDOW_BIT,
                            EGL_ALPHA_SIZE,
                            (layout & (TU_RENDER_BGRX8_ACQUIRE | TU_RENDER_RGBX8_ACQUIRE)) ? 0 : 8,
                            EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglBindAPI(EGL_OPENGL_ES_API) && eglChooseConfig(egl, attrs, &config, 1, &count) &&
          count);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext context = eglCreateContext(egl, config, EGL_NO_CONTEXT, version);
    struct wl_surface* surface = wl_compositor_create_surface(compositor);
    CHECK(surface && context);
    struct wl_egl_window* window = wl_egl_window_create(surface, width, height);
    CHECK(window);
    EGLSurface output = eglCreateWindowSurface(egl, config, (EGLNativeWindowType)window, NULL);
    CHECK(output && eglMakeCurrent(egl, output, output, context) && eglSwapInterval(egl, 0));
    for (int pass = 0; pass < 4; ++pass) {
        // An opaque visual must sample alpha one regardless of the stored
        // value. The receiver checks all four channels after producer exit.
        const int opaque = layout & (TU_RENDER_BGRX8_ACQUIRE | TU_RENDER_RGBX8_ACQUIRE);
        glClearColor(1 - pass % 2, 0, pass % 2, opaque ? 0 : 1);
        glClear(GL_COLOR_BUFFER_BIT);
        // GL window coordinates start at the bottom. Put a marker near the
        // top left so an inverted or mirrored export cannot pass this test.
        glEnable(GL_SCISSOR_TEST);
        glScissor(1, height - 2, 3, 2);
        glClearColor(0, 1, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        CHECK(!glGetError() && eglSwapBuffers(egl, output));
        // An aged buffer must not stall the swap that lets the compositor
        // release it. The second pair also exercises out-of-order callbacks.
        CHECK(wl_display_roundtrip(display) >= 0);
        if (pass == 0)
            usleep(5000);
    }
    CHECK(eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(egl, output) && eglDestroyContext(egl, context) && eglTerminate(egl));
    wl_egl_window_destroy(window);
    wl_surface_destroy(surface);
    wl_compositor_destroy(compositor);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    return 0;
}
