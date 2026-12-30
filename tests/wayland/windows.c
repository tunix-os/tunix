// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "xdg-shell-client.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <tunix/seat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "Wayland scene check %d failed: %s (errno=%d)\n", __LINE__,            \
                    #expression, errno);                                                           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#include "seat_events.h"
#include "toolkit.h"

#include "window.h"

static void render(struct Window* window, uint32_t color, uint32_t format, bool truncate) {
    const int bytes = window->width * window->height * 4;
    const int fd = backing(window, color);
    struct wl_shm_pool* pool = wl_shm_create_pool(window->shm, fd, bytes);
    struct wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, window->width, window->height,
                                                         window->width * 4, format);
    wl_shm_pool_destroy(pool);
    wl_buffer_add_listener(buffer, &buffer_events, window);
    const unsigned expected_frames = window->frames + 1;
    const unsigned expected_releases = window->released + 1;
    if (truncate) {
        CHECK(wl_display_roundtrip(window->display) >= 0);
        CHECK(!ftruncate(fd, 0));
    }
    close(fd);
    wl_surface_attach(window->surface, buffer, 0, 0);
    wl_surface_damage(window->surface, 0, 0, window->width, window->height);
    wl_callback_add_listener(wl_surface_frame(window->surface), &frame_events, window);
    wl_surface_commit(window->surface);
    if (truncate) {
        CHECK(wl_display_roundtrip(window->display) < 0 &&
              wl_display_get_error(window->display) == EPROTO);
        wl_display_disconnect(window->display);
        return;
    }
    while (window->frames < expected_frames)
        CHECK(wl_display_dispatch(window->display) >= 0);
    CHECK(window->released == expected_releases);
    wl_buffer_destroy(buffer);
}

static uint32_t pixel(const char* file, unsigned x, unsigned y) {
    FILE* stream = fopen(file, "rb");
    unsigned width, height;
    CHECK(stream && fscanf(stream, "P6\n%u %u\n255", &width, &height) == 2 &&
          fgetc(stream) == '\n');
    CHECK(width > x && height > y && !fseek(stream, ((size_t)width * y + x) * 3, SEEK_CUR));
    unsigned char rgb[3];
    CHECK(fread(rgb, 1, sizeof(rgb), stream) == sizeof(rgb) && !fclose(stream));
    return (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
}

static void popup_geometry(void* opaque, struct xdg_popup* resource, int32_t x, int32_t y,
                           int32_t width, int32_t height) {
    (void)opaque;
    (void)resource;
    CHECK(x == 20 && y == 18 && width == 20 && height == 20);
}

static void popup_unexpected_dismiss(void* opaque, struct xdg_popup* resource) {
    (void)opaque;
    (void)resource;
    CHECK(false);
}
static const struct xdg_popup_listener popup_events = {.configure = popup_geometry,
                                                       .popup_done = popup_unexpected_dismiss};

static void popup_test(struct Window* parent, const char* capture) {
    struct Window child = {
        .display = parent->display, .shm = parent->shm, .width = 20, .height = 20};
    child.surface = wl_compositor_create_surface(parent->compositor);
    child.xdg = xdg_wm_base_get_xdg_surface(parent->shell, child.surface);
    xdg_surface_add_listener(child.xdg, &surface_events, &child);
    struct xdg_positioner* position = xdg_wm_base_create_positioner(parent->shell);
    xdg_positioner_set_size(position, child.width, child.height);
    xdg_positioner_set_anchor_rect(position, 20, 18, 1, 1);
    xdg_positioner_set_anchor(position, XDG_POSITIONER_ANCHOR_TOP_LEFT);
    xdg_positioner_set_gravity(position, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    xdg_positioner_set_constraint_adjustment(position,
                                             XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X);
    struct xdg_popup* popup = xdg_surface_get_popup(child.xdg, parent->xdg, position);
    xdg_popup_add_listener(popup, &popup_events, NULL);
    xdg_positioner_destroy(position);
    wl_surface_commit(child.surface);
    while (!child.configs)
        CHECK(wl_display_dispatch(child.display) >= 0);
    render(&child, 0x55bb99, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 60, 60) == 0x55bb99 && pixel(capture, 42, 42) == 0x558008);
    xdg_popup_destroy(popup);
    xdg_surface_destroy(child.xdg);
    wl_surface_destroy(child.surface);
    CHECK(wl_display_roundtrip(child.display) >= 0);
}

static void inject(int fd, uint32_t kind, int a, int b) {
    const struct tunix_seat_event event = {kind, 1, a, b};
    CHECK(send(fd, &event, sizeof(event), MSG_NOSIGNAL) == sizeof(event));
}

static void check_seat(int fd, struct Window* first, struct Window* second) {
    struct SeatEvents *a = &first->input, *b = &second->input;
    CHECK(a->keys && b->keys && a->repeat > 0 && b->repeat > 0 && a->delay > 0);
    CHECK(a->keyboard_focus && !b->keyboard_focus && !a->key_presses && !b->key_presses);
    inject(fd, TU_SEAT_MOTION, -144, -104); /* (16,16) lies in the first window only. */
    inject(fd, TU_SEAT_BUTTON, 0x110, 1);
    inject(fd, TU_SEAT_MOTION, 160, 100); /* Keep pointer focus while outside the grabbed window. */
    inject(fd, TU_SEAT_BUTTON, 0x110, 0);
    inject(fd, TU_SEAT_MOTION, -52, -16); /* (124,100) now lies under the raised first window. */
    inject(fd, TU_SEAT_KEY, 42, 1);
    inject(fd, TU_SEAT_KEY, 30, 1);
    for (unsigned i = 0; i < 30 && a->key_presses < 2; ++i)
        CHECK(wl_display_roundtrip(first->display) >= 0);
    CHECK(a->key_presses == 2 && a->last_symbol == XKB_KEY_A && a->clicks == 2 &&
          a->last_motion_x >= 124 && !b->key_presses);
    inject(fd, TU_SEAT_KEY, 30, 0);
    inject(fd, TU_SEAT_KEY, 42, 0);
    inject(fd, TU_SEAT_MOTION, 20, 0); /* x=144 lies in the second window only. */
    inject(fd, TU_SEAT_BUTTON, 0x110, 1);
    inject(fd, TU_SEAT_BUTTON, 0x110, 0);
    inject(fd, TU_SEAT_SCROLL, 0, 1);
    inject(fd, TU_SEAT_KEY, 30, 1);
    inject(fd, TU_SEAT_RESET, 0, 0);
    for (unsigned i = 0; i < 30 && !b->key_presses; ++i)
        CHECK(wl_display_roundtrip(second->display) >= 0);
    CHECK(wl_display_roundtrip(first->display) >= 0);
    CHECK(!a->keyboard_focus && a->key_presses == 2 && b->keyboard_focus && b->key_presses == 1 &&
          b->key_releases == 1 && b->last_symbol == XKB_KEY_a && b->scrolls == 1);
    puts("Wayland seat focus, XKB, repeat policy, pointer grab and reset passed");
}

static void run_clients(const char* capture, bool native, int injection) {
    struct Window first = {.display = wl_display_connect(NULL)};
    CHECK(first.display);
    create_window(&first, 140, 110);
    render(&first, 0xaa0010, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 16, 16) == 0xaa0010 && pixel(capture, 280, 220) == 0x182030);

    struct Window second = {.display = wl_display_connect(NULL)};
    CHECK(second.display);
    create_window(&second, 120, 100);
    render(&second, 0x80008000, WL_SHM_FORMAT_ARGB8888, false);
    CHECK(pixel(capture, 40, 40) == 0x558008 && pixel(capture, 16, 16) == 0xaa0010);
    popup_test(&second, capture);
    if (injection >= 0)
        check_seat(injection, &first, &second);

    unsigned previous = second.configs;
    xdg_toplevel_set_maximized(second.toplevel);
    while (second.configs == previous)
        CHECK(wl_display_dispatch(second.display) >= 0);
    CHECK(second.width >= 320 && second.height >= 240);
    render(&second, 0x004499, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 280, 220) == 0x004499);
    destroy_window(&second);

    struct Window bad = {.display = wl_display_connect(NULL)};
    CHECK(bad.display);
    create_window(&bad, 64, 64);
    render(&bad, 0xeeeeee, WL_SHM_FORMAT_XRGB8888, true);
    render(&first, 0xaaff55, WL_SHM_FORMAT_XRGB8888, false);
    CHECK(pixel(capture, 16, 16) == 0xaaff55 && pixel(capture, 280, 220) == 0x182030);
    pid_t demo = fork();
    CHECK(demo >= 0);
    if (!demo) {
        execl("/usr/bin/weston-simple-shm", "weston-simple-shm", "6", NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(demo, &status, 0) == demo && WIFEXITED(status) && !WEXITSTATUS(status));
    if (native) {
        render(&first, 0xaaff55, WL_SHM_FORMAT_XRGB8888, false);
        puts("Wayland native pixels visible");
        fflush(stdout);
        sleep(3);
    }
    destroy_window(&first);
    puts("Wayland scene qualification passed");
}

static void swap_and_wait(struct Window* window, EGLDisplay display, EGLSurface surface) {
    const unsigned target = window->frames + 1;
    wl_callback_add_listener(wl_surface_frame(window->surface), &frame_events, window);
    if (!eglSwapBuffers(display, surface)) {
        fprintf(stderr, "Wayland EGL swap failed (EGL %#x, GL %#x)\n", eglGetError(), glGetError());
        exit(1);
    }
    while (window->frames < target)
        CHECK(wl_display_dispatch(window->display) >= 0);
}

static void upstream_clients(void) {
    pid_t software = fork();
    CHECK(software >= 0);
    if (!software) {
        execl("/usr/bin/weston-simple-shm", "weston-simple-shm", "90", NULL);
        _exit(127);
    }
    pid_t accelerated = fork();
    CHECK(accelerated >= 0);
    if (!accelerated) {
        execl("/usr/bin/weston-simple-egl", "weston-simple-egl", "-n", "12", NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(accelerated, &status, 0) == accelerated && WIFEXITED(status) &&
          !WEXITSTATUS(status));
    CHECK(waitpid(software, &status, 0) == software && WIFEXITED(status) && !WEXITSTATUS(status));
    puts("Upstream Weston SHM and EGL windows ran together");
}

static void reject_oversized_shm(void) {
    GLint limit;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    CHECK(limit > 0 && limit < 0x1fffffff);
    struct Window bad = {.display = wl_display_connect(NULL)};
    CHECK(bad.display);
    create_window(&bad, 64, 64);
    bad.width = limit + 1;
    bad.height = 1;
    int fd = backing(&bad, 0x2299ff);
    const int stride = bad.width * 4;
    struct wl_shm_pool* pool = wl_shm_create_pool(bad.shm, fd, stride);
    close(fd);
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 0, bad.width, 1, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    wl_surface_attach(bad.surface, buffer, 0, 0);
    wl_surface_commit(bad.surface);
    CHECK(wl_display_roundtrip(bad.display) < 0 && wl_display_get_error(bad.display) == EPROTO);
    wl_display_disconnect(bad.display);
}

static void check_compose_tables(void) {
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    CHECK(context);
    const char* locales[] = {"C.UTF-8", "C.utf8", "en_US.UTF-8"};
    for (size_t i = 0; i < sizeof(locales) / sizeof(locales[0]); ++i) {
        struct xkb_compose_table* table =
            xkb_compose_table_new_from_locale(context, locales[i], XKB_COMPOSE_COMPILE_NO_FLAGS);
        CHECK(table);
        struct xkb_compose_state* state = xkb_compose_state_new(table, XKB_COMPOSE_STATE_NO_FLAGS);
        CHECK(state);
        CHECK(xkb_compose_state_feed(state, XKB_KEY_Multi_key) == XKB_COMPOSE_FEED_ACCEPTED &&
              xkb_compose_state_get_status(state) == XKB_COMPOSE_COMPOSING &&
              xkb_compose_state_feed(state, XKB_KEY_apostrophe) == XKB_COMPOSE_FEED_ACCEPTED &&
              xkb_compose_state_feed(state, XKB_KEY_e) == XKB_COMPOSE_FEED_ACCEPTED &&
              xkb_compose_state_get_status(state) == XKB_COMPOSE_COMPOSED);
        char utf8[8];
        CHECK(xkb_compose_state_get_utf8(state, utf8, sizeof(utf8)) == 2 &&
              !strcmp(utf8, "\xc3\xa9"));
        xkb_compose_state_unref(state);
        xkb_compose_table_unref(table);
    }
    xkb_context_unref(context);
    puts("Wayland XKB Compose tables passed for C.UTF-8 and en_US.UTF-8");
}

static void run_egl(int crash_ready) {
    if (crash_ready < 0) {
        check_compose_tables();
        EGLDisplay probe =
            eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, EGL_DEFAULT_DISPLAY, NULL);
        CHECK(probe != EGL_NO_DISPLAY && eglInitialize(probe, NULL, NULL) && eglTerminate(probe));
    }
    struct Window software = {.display = wl_display_connect(NULL)};
    CHECK(software.display);
    create_window(&software, 140, 110);
    render(&software, 0xaa0010, WL_SHM_FORMAT_XRGB8888, false);

    struct Window window = {.display = wl_display_connect(NULL)};
    CHECK(window.display);
    create_window(&window, 120, 100);
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, window.display, NULL);
    CHECK(display != EGL_NO_DISPLAY);
    if (!eglInitialize(display, NULL, NULL)) {
        fprintf(stderr, "Wayland EGL initialization failed (EGL %#x)\n", eglGetError());
        exit(1);
    }
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    const EGLint attributes[] = {EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,     EGL_ALPHA_SIZE, 8,
                                 EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, attributes, &config, 1, &count) && count);
    struct wl_egl_window* native =
        wl_egl_window_create(window.surface, window.width / 2, window.height / 2);
    CHECK(native);
    EGLSurface surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)native, NULL);
    CHECK(surface != EGL_NO_SURFACE);
    const EGLint options[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, options);
    CHECK(context != EGL_NO_CONTEXT && eglMakeCurrent(display, surface, surface, context));
    CHECK(eglSwapInterval(display, 1));
    // A toolkit can draw before its first configure and withhold the swap
    // until the window becomes visible. Exercise that resize without relying
    // on the order of wl_display.sync and the compositor's configure event.
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFlush();
    wl_egl_window_resize(native, window.width, window.height, 0, 0);
    glViewport(0, 0, window.width, window.height);
    glClearColor(0, 0.5f, 0, 0.5f); /* Premultiplied green at 50% coverage. */
    glClear(GL_COLOR_BUFFER_BIT);
    swap_and_wait(&window, display, surface);
    int attached_width, attached_height;
    wl_egl_window_get_attached_size(native, &attached_width, &attached_height);
    CHECK(attached_width == window.width && attached_height == window.height);
    if (crash_ready >= 0) {
        CHECK(write(crash_ready, "r", 1) == 1);
        close(crash_ready);
        while (wl_display_dispatch(window.display) >= 0) {
        }
        return;
    }
    puts("Wayland EGL first frame passed");
    fflush(stdout);

    wl_egl_window_resize(native, 92, 76, 0, 0);
    EGLint width, height;
    CHECK(eglQuerySurface(display, surface, EGL_WIDTH, &width) && width == 92 &&
          eglQuerySurface(display, surface, EGL_HEIGHT, &height) && height == 76);
    glViewport(0, 0, width, height);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, width, height / 2);
    glClearColor(0, 0, 0.5f, 0.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    swap_and_wait(&window, display, surface);
    wl_egl_window_get_attached_size(native, &width, &height);
    CHECK(width == 92 && height == 76 && glGetError() == GL_NO_ERROR);
    puts("Wayland GPU pixels visible");
    fflush(stdout);
    sleep(3);
    reject_oversized_shm();
    wl_egl_window_resize(native, 240, 144, 0, 0);
    toolkit_frame(240, 144);
    swap_and_wait(&window, display, surface);
    puts("Wayland microui toolkit frame presented through EGL");
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(display, surface) && eglDestroyContext(display, context) &&
          eglTerminate(display));
    wl_egl_window_destroy(native);
    destroy_window(&window);
    destroy_window(&software);
    upstream_clients();
    pid_t toolkit = fork();
    CHECK(toolkit >= 0);
    if (!toolkit) {
        if (setenv("LANG", "C.UTF-8", 1))
            _exit(125);
        execl("/usr/bin/glfw-interop", "glfw-interop", NULL);
        _exit(127);
    }
    int status;
    pid_t collected;
    do {
        collected = waitpid(toolkit, &status, 0);
    } while (collected < 0 && errno == EINTR);
    CHECK(collected == toolkit);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        fprintf(stderr, "GLFW interoperability child wait status %#x\n", status);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    puts("Wayland EGL resize, mixed composition, frame callbacks and release passed");
}

static void run_live_seat(void) {
    CHECK(tunix_seat_control(TU_SEAT_PAUSE, 0) < 0 && errno == EPERM);
    struct Window first = {.display = wl_display_connect(NULL)};
    struct Window second = {.display = wl_display_connect(NULL)};
    CHECK(first.display && second.display);
    create_window(&first, 140, 110);
    render(&first, 0xaaff55, WL_SHM_FORMAT_XRGB8888, false);
    create_window(&second, 120, 100);
    render(&second, 0x80008000, WL_SHM_FORMAT_ARGB8888, false);
    CHECK(first.input.keys && second.input.keys && first.input.keyboard_focus &&
          !second.input.keyboard_focus);
    printf("Wayland live seat ready uid=%u\n", (unsigned)getuid());
    fflush(stdout);
    while (!first.input.key_releases)
        CHECK(wl_display_dispatch(first.display) >= 0);
    CHECK(first.input.key_presses == 1 && first.input.last_symbol == XKB_KEY_a);
    printf("Wayland live seat first key uid=%u\n", (unsigned)getuid());
    fflush(stdout);
    while (second.input.clicks < 2)
        CHECK(wl_display_dispatch(second.display) >= 0);
    CHECK(second.input.keyboard_focus && second.input.last_motion_x > 0);
    printf("Wayland live seat click uid=%u\n", (unsigned)getuid());
    fflush(stdout);
    while (second.input.capabilities)
        CHECK(wl_display_dispatch(second.display) >= 0);
    CHECK(!second.input.keyboard_focus);
    printf("Wayland live seat VT away uid=%u\n", (unsigned)getuid());
    fflush(stdout);
    while (!second.input.keyboard_focus)
        CHECK(wl_display_dispatch(second.display) >= 0);
    printf("Wayland live seat VT returned uid=%u\n", (unsigned)getuid());
    fflush(stdout);
    const unsigned keys = second.input.key_presses, releases = second.input.key_releases;
    while (second.input.key_releases == releases)
        CHECK(wl_display_dispatch(second.display) >= 0);
    CHECK(wl_display_roundtrip(first.display) >= 0);
    CHECK(!first.input.keyboard_focus && first.input.key_presses == 1 &&
          second.input.key_presses == keys + 1 && second.input.last_symbol == XKB_KEY_b);
    destroy_window(&second);
    destroy_window(&first);
    printf("Wayland live keyboard, pointer and isolation passed uid=%u\n", (unsigned)getuid());
}

struct OutputInfo {
    struct wl_output* output;
    int width, height, scale;
    bool named, described, done;
};

static void output_mode(void* opaque, struct wl_output* output, uint32_t flags, int32_t width,
                        int32_t height, int32_t refresh) {
    (void)output;
    struct OutputInfo* info = opaque;
    if ((flags & WL_OUTPUT_MODE_CURRENT) && refresh >= 0) {
        info->width = width;
        info->height = height;
    }
}

static void output_scale(void* opaque, struct wl_output* output, int32_t scale) {
    (void)output;
    ((struct OutputInfo*)opaque)->scale = scale;
}

static void output_done(void* opaque, struct wl_output* output) {
    (void)output;
    struct OutputInfo* info = opaque;
    info->done = info->width && info->height && info->scale && info->named && info->described;
}

static void output_name(void* opaque, struct wl_output* output, const char* name) {
    (void)output;
    ((struct OutputInfo*)opaque)->named = name && *name;
}

static void output_description(void* opaque, struct wl_output* output, const char* description) {
    (void)output;
    ((struct OutputInfo*)opaque)->described = *description != 0;
}

static void output_geometry(void* opaque, struct wl_output* output, int32_t x, int32_t y,
                            int32_t width, int32_t height, int32_t subpixel, const char* make,
                            const char* model, int32_t transform) {
    (void)opaque;
    (void)output;
    (void)width;
    (void)height;
    (void)subpixel;
    (void)make;
    (void)model;
    CHECK(x == 0 && y == 0 && transform == WL_OUTPUT_TRANSFORM_NORMAL);
}

static const struct wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale, output_name, output_description};

static void output_global(void* opaque, struct wl_registry* registry, uint32_t name,
                          const char* interface, uint32_t version) {
    struct OutputInfo* info = opaque;
    if (strcmp(interface, wl_output_interface.name))
        return;
    CHECK(version >= 4 && !info->output);
    info->output = wl_registry_bind(registry, name, &wl_output_interface, 4);
    CHECK(info->output && !wl_output_add_listener(info->output, &output_listener, info));
}

static void output_removed(void* opaque, struct wl_registry* registry, uint32_t name) {
    (void)opaque;
    (void)registry;
    (void)name;
}

static void probe_output(const char* expected) {
    struct wl_display* display = wl_display_connect(NULL);
    CHECK(display);
    struct wl_registry* registry = wl_display_get_registry(display);
    struct OutputInfo info = {0};
    const struct wl_registry_listener listener = {output_global, output_removed};
    CHECK(registry && !wl_registry_add_listener(registry, &listener, &info));
    CHECK(wl_display_roundtrip(display) >= 0 && info.output && wl_display_roundtrip(display) >= 0 &&
          info.done && info.scale == 1);
    char mode[48];
    snprintf(mode, sizeof(mode), "%dx%d", info.width, info.height);
    CHECK(!strcmp(expected, mode));
    wl_output_release(info.output);
    CHECK(wl_display_roundtrip(display) >= 0);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    printf("Wayland output %s scale=1 passed\n", mode);
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "--output")) {
        probe_output(argv[2]);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--egl")) {
        run_egl(-1);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--egl-crash")) {
        run_egl(atoi(argv[2]));
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--native-seat")) {
        run_live_seat();
        return 0;
    }
    if (argc == 2) {
        run_clients(argv[1], true, -1);
        return 0;
    }
    CHECK(argc == 1);
    char runtime[] = "/tmp/wayland-test-XXXXXX";
    CHECK(mkdtemp(runtime) && !setenv("XDG_RUNTIME_DIR", runtime, 1));
    CHECK(!setenv("WAYLAND_DISPLAY", "scene-test", 1));
    char capture[128];
    CHECK(snprintf(capture, sizeof(capture), "%s/capture", runtime) < (int)sizeof(capture));

    int channel[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, channel));
    pid_t server = fork();
    CHECK(server >= 0);
    if (!server) {
        char fd[16];
        CHECK(!fcntl(channel[1], F_SETFD, 0));
        CHECK(snprintf(fd, sizeof(fd), "%d", channel[1]) < (int)sizeof(fd));
        execl("/usr/bin/twc", "twc", "--socket", "scene-test", "--size", "320x240", "--capture",
              capture, "--seat-fd", fd, NULL);
        _exit(127);
    }
    close(channel[1]);
    bool ready = false;
    for (unsigned attempt = 0; attempt < 300 && !ready; ++attempt) {
        ready = access(capture, R_OK) == 0;
        if (!ready)
            usleep(10000);
    }
    CHECK(ready);
    run_clients(capture, false, channel[0]);
    close(channel[0]);
    int status;
    CHECK(!kill(server, SIGTERM) && waitpid(server, &status, 0) == server && WIFEXITED(status) &&
          !WEXITSTATUS(status));
    CHECK(!unlink(capture) && !rmdir(runtime));
    return 0;
}
