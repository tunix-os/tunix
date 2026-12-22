// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <pthread.h>
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <tunix/ipc.h>
#include <tunix/render.h>
#include <unistd.h>
#include "draw.h"

struct Test {
    EGLDisplay display;
    EGLenum api;
};

static void* exercise(void* opaque) {
    const struct Test* test = opaque;
    const int es = test->api == EGL_OPENGL_ES_API;
    EGLint attributes[] = {EGL_RENDERABLE_TYPE, es ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_BIT,
                           EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    const EGLint es_version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    if (!eglBindAPI(test->api) || !eglChooseConfig(test->display, attributes, &config, 1, &count) ||
        !count)
        return opaque;
    const EGLContext ctx =
        eglCreateContext(test->display, config, EGL_NO_CONTEXT, es ? es_version : NULL);
    if (!ctx || !eglMakeCurrent(test->display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
        return opaque;

    printf("%s renderer: %s\n", es ? "GLES" : "GL", glGetString(GL_RENDERER));
    int error = draw_and_readback();
    if (!eglMakeCurrent(test->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ||
        !eglDestroyContext(test->display, ctx) || !eglReleaseThread())
        error = 1;
    return error ? opaque : NULL;
}

#include <EGL/egltunix.h>

static int offer_frame(EGLDisplay display, EGLContext context, unsigned width, unsigned height,
                       int control_fd) {
    GLuint texture;
    CHECK(!draw_texture(width, height, &texture, 0));
    glFinish();
    EGLImage image = eglCreateImage(display, context, EGL_GL_TEXTURE_2D,
                                    (EGLClientBuffer)(uintptr_t)texture, NULL);
    CHECK(image != EGL_NO_IMAGE);
    int leaf = eglExportTunixImageTUNIX(display, image);
    CHECK(leaf >= 0);
    struct tunix_render_allocation info;
    CHECK(!ioctl(leaf, TU_RENDER_DESCRIBE, &info) && info.layout.rights == TU_RENDER_SAMPLE &&
          info.layout.width == width && info.layout.height == height);
    char tag = 'p';
    struct iovec payload = {&tag, sizeof(tag)};

    union {
        struct cmsghdr align;
        char raw[CMSG_SPACE(sizeof(int))];
    } control = {};
    struct msghdr message = {.msg_iov = &payload,
                             .msg_iovlen = 1,
                             .msg_control = control.raw,
                             .msg_controllen = sizeof(control.raw)};
    struct cmsghdr* header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(leaf));
    memcpy(CMSG_DATA(header), &leaf, sizeof(leaf));
    CHECK(sendmsg(control_fd, &message, MSG_NOSIGNAL) == 1);
    close(leaf);
    CHECK(eglDestroyImage(display, image));
    glDeleteTextures(1, &texture);
    return 0;
}

static int present(EGLDisplay display, unsigned width, unsigned height, int control_fd) {
    CHECK(width && height);
    EGLConfig config;
    EGLint count;
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                            EGL_PBUFFER_BIT, EGL_NONE};
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    CHECK(context && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    CHECK(!offer_frame(display, context, 64, 48, control_fd));
    CHECK(!offer_frame(display, context, width, height, control_fd));
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    // Parent kills the renderer after receiving both texture leaves. The
    // driver must preserve them while reclaiming this client's other state.
    for (;;)
        pause();
}

int main(int argc, char** argv) {
    const int control = argc == 5 && !strcmp(argv[1], "--present") ? strtol(argv[4], NULL, 10) : -1;
#define INITIALIZE(condition)                                                                      \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            if (control >= 0) {                                                                    \
                char diag[96];                                                                     \
                snprintf(diag, sizeof(diag), "line %u: EGL error %x errno %d", __LINE__,           \
                         eglGetError(), errno);                                                    \
                send(control, diag, strlen(diag), MSG_NOSIGNAL);                                   \
            }                                                                                      \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)
    const int gpu = tunix_service_connect(TU_RENDER_SCOPE, "render", SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (gpu >= 0) {
        close(gpu);
        CHECK(!setenv("GALLIUM_DRIVER", "virpipe", 1));
    }
    EGLDisplay display =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    INITIALIZE(display != EGL_NO_DISPLAY);
    EGLint major, minor;
    INITIALIZE(eglInitialize(display, &major, &minor));
    CHECK(major == 1 && minor >= 5);
    if (control >= 0) {
        const int error =
            present(display, strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10), control);
        INITIALIZE(!error);
        return 0;
    }
#undef INITIALIZE
    struct Test tests[] = {{display, EGL_OPENGL_ES_API}, {display, EGL_OPENGL_API}};
    pthread_t workers[sizeof(tests) / sizeof(tests[0])];
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); ++i)
        CHECK(!pthread_create(&workers[i], NULL, exercise, &tests[i]));
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); ++i) {
        void* error;
        CHECK(!pthread_join(workers[i], &error) && !error);
    }
    CHECK(eglTerminate(display));
    puts("Mesa EGL qualification passed");
    return 0;
}
