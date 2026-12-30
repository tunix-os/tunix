// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A client that does not call wl_display_roundtrip after every swap.
// Measure sustained EGL submissions separately from physical refresh.
#include "xdg-shell-client.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "Wayland swaps %d failed: %s (errno=%d)\n", __LINE__, #expression,     \
                    errno);                                                                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

// As with the latency client, run against any compositor's seat.
#define LATENCY_PROBE 1
#include "seat_events.h"
#include "window.h"

static uint64_t ns(clockid_t clock) {
    struct timespec ts;
    CHECK(!clock_gettime(clock, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void draw(struct Window* window, EGLDisplay display, EGLSurface surface, unsigned frame) {
    glClearColor(0.03f, 0.06f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(frame % 600, 0, 40, 480);
    glClearColor(0.05f, 0.72f, 0.92f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    CHECK(eglSwapBuffers(display, surface));
    // EGL reads events on its private queue. Dispatch any accumulated
    // configure and seat events without waiting for a compositor reply.
    CHECK(wl_display_dispatch_pending(window->display) >= 0);
}

int main(void) {
    struct Window window = {.display = wl_display_connect(NULL)};
    CHECK(window.display);
    create_window(&window, 640, 480);
    xdg_toplevel_set_title(window.toplevel, "Wayland swap test");
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, window.display, NULL);
    CHECK(display != EGL_NO_DISPLAY && eglInitialize(display, NULL, NULL));
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    const EGLint attrs[] = {EGL_SURFACE_TYPE,
                            EGL_WINDOW_BIT,
                            EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT,
                            EGL_RED_SIZE,
                            8,
                            EGL_GREEN_SIZE,
                            8,
                            EGL_BLUE_SIZE,
                            8,
                            EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    struct wl_egl_window* native = wl_egl_window_create(window.surface, 640, 480);
    CHECK(native);
    EGLSurface surface = eglCreateWindowSurface(display, config, (EGLNativeWindowType)native, NULL);
    CHECK(surface != EGL_NO_SURFACE);
    const EGLint options[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, options);
    CHECK(ctx != EGL_NO_CONTEXT && eglMakeCurrent(display, surface, surface, ctx));
    CHECK(eglSwapInterval(display, 0));
    glViewport(0, 0, 640, 480);
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    CHECK(renderer && *renderer);
    for (unsigned i = 0; i < 128; ++i)
        draw(&window, display, surface, i);
    CHECK(wl_display_roundtrip(window.display) >= 0);

    const uint64_t start = ns(CLOCK_MONOTONIC), cpu = ns(CLOCK_THREAD_CPUTIME_ID);
    unsigned frames = 0;
    uint64_t end;
    do {
        draw(&window, display, surface, frames++);
        end = ns(CLOCK_MONOTONIC);
    } while (end - start < 2000000000);
    const uint64_t used = ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
    glFinish();
    CHECK(glGetError() == GL_NO_ERROR && wl_display_roundtrip(window.display) >= 0);
    int width, height;
    wl_egl_window_get_attached_size(native, &width, &height);
    printf("Wayland swaps %dx%d frames=%u start=%" PRIu64 " elapsed=%" PRIu64 " cpu=%" PRIu64
           " ns renderer=%s\n",
           width, height, frames, start, end - start, used, renderer);

    // Exercise the live compositor's pool outside the timing interval.
    // Change geometry twice without a round trip between commits. Releases
    // for either size can race the next swap on EGL's private event queue.
    const int sizes[][2] = {{804, 512}, {640, 480}};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
        wl_egl_window_resize(native, sizes[i][0], sizes[i][1], 0, 0);
        glViewport(0, 0, sizes[i][0], sizes[i][1]);
        draw(&window, display, surface, i);
        wl_egl_window_get_attached_size(native, &width, &height);
        CHECK(width == sizes[i][0] && height == sizes[i][1]);
    }
    CHECK(glGetError() == GL_NO_ERROR && wl_display_roundtrip(window.display) >= 0);

    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(display, surface) && eglDestroyContext(display, ctx) &&
          eglTerminate(display));
    wl_egl_window_destroy(native);
    destroy_window(&window);
    return 0;
}
