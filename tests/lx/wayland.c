// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A Linux xdg-shell client. Never link Tunix headers or the native Wayland
// libraries. Optional --check reads a separately granted compositor capture.
#define _GNU_SOURCE
#include "xdg-shell-client.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#ifdef LX_WINDOW_EGL
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#endif

#define REQUIRE(test)                                                                              \
    do {                                                                                           \
        if (!(test)) {                                                                             \
            fprintf(stderr, "lx-window: %s: %s\n", #test, strerror(errno));                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

struct Window {
    struct wl_compositor* compositor;
    struct wl_shm* shm;
    struct xdg_wm_base* wm;
    int configured, painted, released;
};

static void global(void* data, struct wl_registry* registry, uint32_t id, const char* interface,
                   uint32_t version) {
    struct Window* window = data;
    (void)version;
    if (!strcmp(interface, "wl_compositor"))
        window->compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    if (!strcmp(interface, "wl_shm"))
        window->shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
    if (!strcmp(interface, "xdg_wm_base"))
        window->wm = wl_registry_bind(registry, id, &xdg_wm_base_interface, 1);
}

static void removed(void* data, struct wl_registry* registry, uint32_t id) {
    (void)data;
    (void)registry;
    (void)id;
}

static void ping(void* data, struct xdg_wm_base* wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static void configure(void* data, struct xdg_surface* surface, uint32_t serial) {
    xdg_surface_ack_configure(surface, serial);
    ((struct Window*)data)->configured = 1;
}

static void presented(void* data, struct wl_callback* callback, uint32_t ms) {
    (void)ms;
    ((struct Window*)data)->painted = 1;
    wl_callback_destroy(callback);
}
#ifdef LX_WINDOW_EGL
// A normal Wayland client uses the same socket as xdg-shell. The Mesa
// backend consumes the explicit render grant, never a display/seat grant.
static int accelerate(struct Window* window, struct wl_display* connection,
                      struct wl_surface* surface) {
    REQUIRE(!setenv("GALLIUM_DRIVER", "virpipe", 1));
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, connection, NULL);
    REQUIRE(display && eglInitialize(display, NULL, NULL));
    const EGLint attributes[] = {EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,     EGL_ALPHA_SIZE, 8,
                                 EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    const EGLint options[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig config;
    EGLint count;
    REQUIRE(eglBindAPI(EGL_OPENGL_ES_API) &&
            eglChooseConfig(display, attributes, &config, 1, &count) && count);
    struct wl_egl_window* native = wl_egl_window_create(surface, 96, 80);
    REQUIRE(native);
    EGLSurface output = eglCreateWindowSurface(display, config, (EGLNativeWindowType)native, NULL);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, options);
    REQUIRE(output && context && eglMakeCurrent(display, output, output, context));
    const struct wl_callback_listener events = {presented};
    for (unsigned frame = 0; frame < 3; ++frame) {
        if (frame == 1)
            wl_egl_window_resize(native, 224, 144, 0, 0);
        const int w = frame ? 224 : 96, h = frame ? 144 : 80;
        glViewport(0, 0, w, h);
        glClearColor(frame == 2 ? 0.0f : 1.0f, 1, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, w / 2, h);
        glClearColor(0, 0, 1, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        REQUIRE(glGetError() == GL_NO_ERROR);
        window->painted = 0;
        struct wl_callback* callback = wl_surface_frame(surface);
        REQUIRE(callback && !wl_callback_add_listener(callback, &events, window));
        REQUIRE(eglSwapBuffers(display, output));
        while (!window->painted)
            REQUIRE(wl_display_dispatch(connection) >= 0);
        int aw, ah;
        wl_egl_window_get_attached_size(native, &aw, &ah);
        REQUIRE(aw == w && ah == h);
    }
    // Allow the independent host display capture to inspect the final
    // scanout. This delay is in the fixture only, outside frame timing.
    puts("Linux Wayland EGL: resized frame visible");
    fflush(stdout);
    sleep(3);
    REQUIRE(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    REQUIRE(eglDestroySurface(display, output) && eglDestroyContext(display, context) &&
            eglTerminate(display));
    wl_egl_window_destroy(native);
    return 0;
}
#else
static void release(void* data, struct wl_buffer* buffer) {
    (void)buffer;
    ((struct Window*)data)->released = 1;
}

enum { width = 224, height = 144, size = width * height * 4 };

static uint32_t pixel(unsigned x, unsigned y) {
    return (x ^ y) & 32 ? 0xff3377bb : 0xffeeaa22;
}

static int capture(const char* name) {
    FILE* stream = fopen(name, "rb");
    REQUIRE(stream);
    unsigned w, h;
    int offset = 0;
    REQUIRE(fscanf(stream, "P6\n%u %u\n255%n", &w, &h, &offset) == 2 && offset &&
            fgetc(stream) == '\n');
    REQUIRE(w >= width && h >= height);
    unsigned matches = 0;
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            unsigned char rgb[3];
            REQUIRE(fread(rgb, 1, 3, stream) == 3);
            unsigned c = 0xff000000u | (rgb[0] << 16) | (rgb[1] << 8) | rgb[2];
            if (c == pixel(0, 0) || c == pixel(32, 0))
                ++matches;
        }
    REQUIRE(!fclose(stream));
    REQUIRE(matches == width * height);
    printf("Linux Wayland: %u wl_shm pixels verified against native compositor\n", matches);
    return 0;
}

#endif

int main(int argc, char** argv) {
    struct Window window = {0};
    struct wl_display* display = wl_display_connect(NULL);
    REQUIRE(display);
    struct wl_registry* registry = wl_display_get_registry(display);
    const struct wl_registry_listener events = {global, removed};
    REQUIRE(registry && !wl_registry_add_listener(registry, &events, &window));
    REQUIRE(wl_display_roundtrip(display) >= 0 && window.compositor && window.wm && window.shm);
    const struct xdg_wm_base_listener pings = {ping};
    REQUIRE(!xdg_wm_base_add_listener(window.wm, &pings, &window));
    struct wl_surface* surface = wl_compositor_create_surface(window.compositor);
    REQUIRE(surface);
    struct xdg_surface* xdg = xdg_wm_base_get_xdg_surface(window.wm, surface);
    const struct xdg_surface_listener configs = {configure};
    REQUIRE(xdg && !xdg_surface_add_listener(xdg, &configs, &window));
    struct xdg_toplevel* view = xdg_surface_get_toplevel(xdg);
    REQUIRE(view);
    xdg_toplevel_set_title(view, "Linux Wayland client");
    wl_surface_commit(surface);
    while (!window.configured)
        REQUIRE(wl_display_dispatch(display) >= 0);
#ifdef LX_WINDOW_EGL
    (void)argc;
    (void)argv;
    REQUIRE(!accelerate(&window, display, surface));
#else
    int fd = memfd_create("lx-window", MFD_CLOEXEC);
    REQUIRE(fd >= 0 && !ftruncate(fd, size));
    uint32_t* bytes = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    REQUIRE(bytes != MAP_FAILED);
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x)
            bytes[y * width + x] = pixel(x, y);
    struct wl_shm_pool* pool = wl_shm_create_pool(window.shm, fd, size);
    REQUIRE(pool && !close(fd) && !munmap(bytes, size));
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    const struct wl_buffer_listener buffer_events = {release};
    REQUIRE(buffer && !wl_buffer_add_listener(buffer, &buffer_events, &window));
    struct wl_callback* callback = wl_surface_frame(surface);
    const struct wl_callback_listener painted = {presented};
    REQUIRE(callback && !wl_callback_add_listener(callback, &painted, &window));
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, width, height);
    wl_surface_commit(surface);
    while (!window.painted)
        REQUIRE(wl_display_dispatch(display) >= 0);
    if (argc == 3 && !strcmp(argv[1], "--check")) {
        REQUIRE(window.released && !capture(argv[2]));
    } else {
        sleep(2);
    }
    wl_buffer_destroy(buffer);
#endif
    xdg_toplevel_destroy(view);
    xdg_surface_destroy(xdg);
    wl_surface_destroy(surface);
    wl_shm_destroy(window.shm);
    wl_compositor_destroy(window.compositor);
    xdg_wm_base_destroy(window.wm);
    wl_registry_destroy(registry);
    wl_display_flush(display);
    wl_display_disconnect(display);
    return 0;
}
