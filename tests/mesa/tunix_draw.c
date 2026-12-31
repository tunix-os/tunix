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
#include <tunix/render_selection.h>
#include <tunix/render_image.h>
#include <tunix/render.h>
#include <unistd.h>
#include "draw.h"
#include "profile.h"
#include "throughput.h"
#include "virgl_ownership.h"

struct Test {
    EGLDisplay display;
    EGLenum api;
};

// Both contexts share the winsys. Grow their transfer window in different
// orders, with different contents, and verify every row after a GPU edit.
// A second map may race the first context's copy out of a borrowed readback.
static int concurrent_pixels(int es) {
    GLuint texture, framebuffer;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glDisable(GL_DITHER);
    for (unsigned pass = 0; pass < 4; pass++) {
        const unsigned w = (pass + es) % 2 ? 769 : 513, h = 385 + 64 * pass;
        const size_t bytes = w * h * sizeof(uint32_t);
        uint32_t* input = malloc(bytes);
        uint32_t* output = malloc(bytes);
        CHECK(input && output);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        for (unsigned frame = 0; frame < 4; frame++) {
            for (unsigned p = 0; p < w * h; p++)
                input[p] = p ^ (frame << 24) ^ (es ? 0xf134a568u : 0x72ed91bcu);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, input);
            glEnable(GL_SCISSOR_TEST);
            glScissor(0, frame, w, 1);
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
            memset(input + frame * w, 255, w * sizeof(*input));
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, output);
            CHECK(glGetError() == GL_NO_ERROR && !memcmp(input, output, bytes));
        }
        if (pass == 0) {
            // Share the transport between a context issuing unpaced command
            // buffers and one queuing transfer descriptors. Finishing each
            // row would hide early reuse of a still-pending command range.
            glEnable(GL_SCISSOR_TEST);
            for (unsigned row = 0; row < h; ++row) {
                uint32_t* pixels = input + row * w;
                if (es) {
                    glScissor(0, row, w, 1);
                    glClearColor(1, row & 1, 0, 1);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glFlush();
                    for (unsigned x = 0; x < w; ++x)
                        pixels[x] = (row & 1) ? 0xff00ffffu : 0xff0000ffu;
                } else {
                    for (unsigned x = 0; x < w; ++x)
                        pixels[x] ^= 0x538ae123u;
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, row, w, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                                    pixels);
                }
            }
            glDisable(GL_SCISSOR_TEST);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, output);
            CHECK(glGetError() == GL_NO_ERROR && !memcmp(input, output, bytes));
        }
        free(output);
        free(input);
    }
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    return 0;
}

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
    int error = draw_and_readback() || concurrent_pixels(es);
    if (!eglMakeCurrent(test->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) ||
        !eglDestroyContext(test->display, ctx) || !eglReleaseThread())
        error = 1;
    return error ? opaque : NULL;
}

#include <EGL/egltunix_render.h>

static int offer_frame(EGLDisplay display, EGLContext context, unsigned width, unsigned height,
                       int control_fd, uint64_t layouts) {
    GLuint texture;
    CHECK(!draw_texture(width, height, &texture, 0));
    glFinish();
    EGLImage image = eglCreateImage(display, context, EGL_GL_TEXTURE_2D,
                                    (EGLClientBuffer)(uintptr_t)texture, NULL);
    CHECK(image != EGL_NO_IMAGE);
    int leaf = eglExportTunixImageForLayoutsTUNIX(display, image, layouts);
    CHECK(leaf >= 0);
    struct tunix_render_single view = {
        .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
    CHECK(!ioctl(leaf, TU_RENDER_DESCRIBE_IMAGE, &view) &&
          (tunix_render_snapshot_layout(&view) & layouts) && view.image.width == width &&
          view.image.height == height);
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

static int present(EGLDisplay display, unsigned width, unsigned height, int control_fd,
                   uint64_t layouts) {
    CHECK(width && height);
    EGLConfig config;
    EGLint count;
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                            EGL_PBUFFER_BIT, EGL_NONE};
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    CHECK(context && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    CHECK(!offer_frame(display, context, 64, 48, control_fd, layouts));
    CHECK(!offer_frame(display, context, width, height, control_fd, layouts));
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    // Parent kills the renderer after receiving both texture leaves. The
    // driver must preserve them while reclaiming this client's other state.
    for (;;)
        pause();
}

int main(int argc, char** argv) {
    const int control = argc == 7 && !strcmp(argv[1], "--present") ? strtol(argv[4], NULL, 10) : -1;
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
    const int pressure = argc == 3 && !strcmp(argv[1], "--pressure");
    const int benchmark = argc == 2 && !strcmp(argv[1], "--benchmark");
    const int staging = argc == 2 && !strcmp(argv[1], "--staging");
    const size_t aperture = pressure ? strtoul(argv[2], NULL, 10) : 0;
    if (pressure) {
        // Connect after fork. This client must consume its own mapping grant.
        // The parent can only repeat the allocation if the abandoned range
        // was reclaimed and its entire contents initialized for the new owner.
        const pid_t child = fork();
        CHECK(child >= 0);
        if (!child)
            _exit(probe_ownership(0, aperture, 1, 0));
        int status;
        CHECK(waitpid(child, &status, 0) == child && !status);
        CHECK(aperture && !probe_ownership(0, aperture, 0, 0));
    }

    const uint64_t exact = control >= 0 ? strtoull(argv[5], NULL, 10) : 0;
    const uint64_t previous = tunix_render_select(exact);
    EGLDisplay display =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    INITIALIZE(display != EGL_NO_DISPLAY);
    EGLint major, minor;
    INITIALIZE(eglInitialize(display, &major, &minor));
    tunix_render_select(previous);
    struct tunix_render_provider info;
    INITIALIZE(eglQueryTunixRendererTUNIX(display, &info));
    CHECK(major == 1 && minor >= 5);
    if (control >= 0) {
        const uint64_t layouts = strtoull(argv[6], NULL, 10);
        INITIALIZE(exact && info.provider == exact && (info.exports & layouts));
        const int error = present(display, strtoul(argv[2], NULL, 10),
                                  strtoul(argv[3], NULL, 10), control, layouts);
        INITIALIZE(!error);
        return 0;
    }
#undef INITIALIZE
    CHECK(!(pressure || staging) || (info.flags & TU_RENDER_ACCELERATED));
    if (!pressure && !staging && info.protocol == TU_VIRGL_PROTOCOL &&
        info.revision == TU_VIRGL_REVISION)
        CHECK(!probe_ownership(info.provider, 0, 0, benchmark));
    if (staging) {
        // The disposable guest has restricted new service mappings.
        // Drawing and texture transfers must still use the real renderer.
        CHECK(probe_api(display, EGL_OPENGL_ES_API, 3, 0));
        CHECK(eglTerminate(display));
        puts("VA staging under mapping pressure passed");
        return 0;
    }
    probe_profiles(display);
    if (benchmark)
        CHECK(!benchmark_gl(display));
    struct Test tests[] = {{display, EGL_OPENGL_ES_API}, {display, EGL_OPENGL_API}};
    pthread_t workers[sizeof(tests) / sizeof(tests[0])];
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); ++i)
        CHECK(!pthread_create(&workers[i], NULL, exercise, &tests[i]));
    for (unsigned i = 0; i < sizeof(workers) / sizeof(workers[0]); ++i) {
        void* error;
        CHECK(!pthread_join(workers[i], &error) && !error);
    }
    if (pressure)
        CHECK(!probe_context_loss(display, info.provider));
    CHECK(eglTerminate(display));
    if (pressure) {
        // Reopen the provider instead of replaying any interrupted work.
        CHECK(eglInitialize(display, NULL, NULL));
        CHECK(probe_api(display, EGL_OPENGL_ES_API, 3, 0));
        CHECK(eglTerminate(display));
        puts("VA fresh context after disconnect passed");
    }
    puts("Mesa EGL qualification passed");
    return 0;
}
