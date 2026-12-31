// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Shared EGL contract. No hardware protocol, bus, renderer name, or display
// service is required. Run each process with an independently selected screen.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/egltunix_render.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <tunix/render.h>
#include <tunix/render_image.h>
#include <tunix/render_linear.h>
#include <tunix/render_selection.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            dprintf(2, "exchange failed at %d %s errno=%d EGL=%x GL=%x\n", __LINE__, #x, errno,    \
                    eglGetError(), glGetError());                                                  \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

#include "render_queue.h"

enum { width = 17, height = 11 };

// The reference protocol publishes an immutable object. A valid layout alone
// is insufficient, and admission failures must leave the connection usable.
static int check_linear_storage(uint64_t provider) {
    struct tunix_render_provider info;
    int fd = tunix_render_connect(provider, 0, &info);
    CHECK(fd >= 0 && info.protocol == TU_LINEAR_PROTOCOL && info.revision == TU_LINEAR_REVISION);
    int pixels = memfd_create("linear-probe", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    CHECK(pixels >= 0 && !ftruncate(pixels, 4));
    struct tunix_linear_request request = {.sequence = info.result.sequence,
                                           .operation = TU_LINEAR_EXPORT,
                                           .width = 1,
                                           .height = 1,
                                           .format = TU_RENDER_ARGB8888,
                                           .plane = {0, 4, 4},
                                           .bytes = 4};
    const struct tunix_render_request fence = {.operation = TU_RENDER_FENCE};
    CHECK(!check_render_queue(fd, &info, &request.sequence, &fence));
    struct tunix_render_completion reply;
    int leaf;
    // A provider can exchange images without offering shared command lanes.
    const struct tunix_render_request lane = {.sequence = ++request.sequence,
                                              .operation = TU_RENDER_LANE,
                                              .arguments.lane.bytes = (uint64_t)getpagesize()};
    CHECK(!tunix_render_exchange(fd, &lane, sizeof(lane), -1, &reply, &leaf));
    CHECK(reply.error == ENOTSUP && leaf == -1);
    ++request.sequence;
    CHECK(!tunix_render_exchange(fd, &request, sizeof(request), pixels, &reply, &leaf));
    CHECK(reply.error == EINVAL && leaf == -1);
    CHECK(!fcntl(pixels, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL));
    request.bytes = 8; // Valid image extent, larger than the sealed storage.
    ++request.sequence;
    CHECK(!tunix_render_exchange(fd, &request, sizeof(request), pixels, &reply, &leaf));
    CHECK(reply.error == EINVAL && leaf == -1);
    request.bytes = 4;

    // Grow through multiple poll-array reallocations, then free alternate
    // entries while checking that every surviving watch still names its leaf.
    enum { count = 37 };

    int leaves[count];
    for (unsigned i = 0; i < count; ++i) {
        ++request.sequence;
        CHECK(!tunix_render_exchange(fd, &request, sizeof(request), pixels, &reply, &leaves[i]));
        CHECK(!reply.error && leaves[i] >= 0);
    }
    for (unsigned i = 0; i < count; i += 2)
        close(leaves[i]);
    struct tunix_linear_request import = {.sequence = request.sequence,
                                          .operation = TU_LINEAR_IMPORT};
    for (unsigned i = 1; i < count; i += 2) {
        ++import.sequence;
        int copy;
        CHECK(!tunix_render_exchange(fd, &import, sizeof(import), leaves[i], &reply, &copy));
        CHECK(!reply.error && copy >= 0 && fcntl(copy, F_GET_SEALS) == fcntl(pixels, F_GET_SEALS));
        close(copy);
        close(leaves[i]);
    }
    close(pixels);
    close(fd);
    return 0;
}

static void pattern(unsigned char* rgba) {
    for (unsigned y = 0; y < height; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            *rgba++ = 3 + x * 11;
            *rgba++ = 5 + y * 13;
            *rgba++ = 211 - x - y;
            *rgba++ = 255;
        }
    }
}

static int transfer(int channel, int* leaf, int sending) {
    union {
        struct cmsghdr alignment;
        unsigned char data[CMSG_SPACE(sizeof(int))];
    } control = {0};

    char marker = 't';
    struct iovec payload = {&marker, sizeof(marker)};
    struct msghdr m = {.msg_iov = &payload,
                       .msg_iovlen = 1,
                       .msg_control = control.data,
                       .msg_controllen = sizeof(control.data)};
    if (sending) {
        struct cmsghdr* h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(h), leaf, sizeof(*leaf));
        CHECK(sendmsg(channel, &m, MSG_NOSIGNAL) == 1);
    } else {
        CHECK(recvmsg(channel, &m, MSG_CMSG_CLOEXEC) == 1 && marker == 't');
        struct cmsghdr* h = CMSG_FIRSTHDR(&m);
        CHECK(h && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS &&
              h->cmsg_len == CMSG_LEN(sizeof(int)));
        memcpy(leaf, CMSG_DATA(h), sizeof(*leaf));
    }
    return 0;
}

struct screen {
    EGLDisplay display;
    EGLContext context;
    struct tunix_render_provider renderer;
};

static int open_screen(struct screen* out, uint64_t exact, int expect_device) {
    struct screen* s = out;
    const uint64_t previous = tunix_render_select(exact);
    s->display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(s->display && eglInitialize(s->display, NULL, NULL));
    CHECK(tunix_render_select(previous) == exact);
    CHECK(eglQueryTunixRendererTUNIX(s->display, &s->renderer));
    CHECK(!exact || s->renderer.provider == exact);
    CHECK(!!(s->renderer.flags & TU_RENDER_ACCELERATED) == expect_device);
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                            EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglBindAPI(EGL_OPENGL_ES_API) && eglChooseConfig(s->display, attrs, &config, 1, &count) &&
          count);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    s->context = eglCreateContext(s->display, config, EGL_NO_CONTEXT, version);
    CHECK(s->context && eglMakeCurrent(s->display, EGL_NO_SURFACE, EGL_NO_SURFACE, s->context));
    return 0;
}

static int close_screen(struct screen* s) {
    CHECK(eglMakeCurrent(s->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(s->display, s->context));
    CHECK(eglTerminate(s->display) && eglReleaseThread());
    return 0;
}

static int produce(int channel, int device) {
    struct screen s;
    CHECK(!open_screen(&s, 0, device) && s.renderer.exports);
    unsigned char pixels[width * height * 4];
    pattern(pixels);
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glFinish();
    CHECK(!glGetError());
    EGLImage image = eglCreateImage(s.display, s.context, EGL_GL_TEXTURE_2D,
                                    (EGLClientBuffer)(uintptr_t)texture, NULL);
    CHECK(image);
    CHECK(eglExportTunixImageForLayoutsTUNIX(s.display, image, ~s.renderer.exports) == -1);
    CHECK(eglGetError() == EGL_BAD_MATCH);
    int leaf = eglExportTunixImageTUNIX(s.display, image);
    CHECK(leaf >= 0);
    // Mutate the original before sending, then exit. Neither the mutation nor
    // loss of the producer context may affect the bytes sampled in the parent.
    memset(pixels, 0, sizeof(pixels));
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glFinish();
    CHECK(!glGetError() && eglDestroyImage(s.display, image));
    glDeleteTextures(1, &texture);
    CHECK(!transfer(channel, &leaf, 1));
    close(leaf);
    return close_screen(&s);
}

static int sample(struct screen* s, int leaf, uint64_t layouts, unsigned frame) {
    struct tunix_render_single view;
    EGLImage image = eglImportTunixSnapshotTUNIX(s->display, leaf, &view);
    CHECK(image && (s->renderer.imports & layouts & tunix_render_snapshot_layout(&view)));
    CHECK(view.image.width == width && view.image.height == height &&
          view.image.provider == s->renderer.provider);
    // A window manager can keep two views of one immutable allocation
    // during a flip. Either view can retire first. Sample the survivor.
    EGLImage second = eglImportTunixSnapshotTUNIX(s->display, leaf, NULL);
    CHECK(second && second != image);
    if (frame % 2) {
        CHECK(eglDestroyImage(s->display, second));
    } else {
        CHECK(eglDestroyImage(s->display, image));
        image = second;
    }
    GLuint textures[2], framebuffer;
    glGenTextures(2, textures);
    glBindTexture(GL_TEXTURE_2D, textures[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glBindTexture(GL_TEXTURE_2D, textures[1]);
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC attach =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    CHECK(attach);
    attach(GL_TEXTURE_2D, image);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    CHECK(!glGetError() && eglDestroyImage(s->display, image));
    const char* shader[] = {"attribute vec2 p; varying vec2 uv; void main(){"
                            "gl_Position=vec4(p,0.,1.);uv=(p+1.)*.5;}",
                            "precision mediump float; varying vec2 uv; uniform sampler2D s;"
                            "void main(){gl_FragColor=texture2D(s,uv);}"};
    GLuint program = glCreateProgram();
    for (int i = 0; i < 2; ++i) {
        GLuint stage = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(stage, 1, &shader[i], NULL);
        glCompileShader(stage);
        glAttachShader(program, stage);
        glDeleteShader(stage);
    }
    glBindAttribLocation(program, 0, "p");
    glLinkProgram(program);
    glUseProgram(program);
    const float xy[] = {-1, -1, 3, -1, -1, 3};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, xy);
    glViewport(0, 0, width, height);
    glDisable(GL_DITHER);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    unsigned char actual[width * height * 4], expected[sizeof(actual)];
    pattern(expected);
    if (frame) {
        // Texture row zero represents the top of a Wayland surface. The
        // untransformed texture-to-FBO pass preserves this row order.
        for (size_t i = 0; i < sizeof(expected); i += 4) {
            const size_t x = i / 4 % width, y = i / 4 / width;
            const int marker = y < 2 && x >= 1 && x < 4;
            expected[i] = !marker && frame == 1 ? 255 : 0;
            expected[i + 1] = marker ? 255 : 0;
            expected[i + 2] = !marker && frame == 2 ? 255 : 0;
        }
    }
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, actual);
    CHECK(!glGetError());
    for (size_t i = 0; i < sizeof(actual); ++i) {
        if (actual[i] != expected[i]) {
            fprintf(stderr, "frame %u pixel %zu,%zu channel %zu got %u expected %u\n", frame,
                    i / 4 % width, i / 4 / width, i % 4, actual[i], expected[i]);
            return 1;
        }
    }
    glDeleteProgram(program);
    glDeleteTextures(2, textures);
    glDeleteFramebuffers(1, &framebuffer);
    return 0;
}

#include "window.h"

int main(int argc, char** argv) {
    CHECK(argc == 2);
    struct screen s;
    if (!strcmp(argv[1], "software")) {
        CHECK(!open_screen(&s, 0, 0));
        CHECK(!s.renderer.provider && !s.renderer.context && !s.renderer.protocol &&
              !s.renderer.imports && !s.renderer.exports);
        CHECK(!close_screen(&s));
    } else {
        const int device = !strcmp(argv[1], "device");
        CHECK(device || !strcmp(argv[1], "linear"));
        int fds[2];
        CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds));
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(fds[0]);
            _exit(produce(fds[1], device));
        }
        close(fds[1]);
        int leaf, status;
        CHECK(!transfer(fds[0], &leaf, 0));
        close(fds[0]);
        CHECK(waitpid(child, &status, 0) == child && !status);
        struct tunix_render_single view = {
            .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
        CHECK(!ioctl(leaf, TU_RENDER_DESCRIBE_IMAGE, &view));
        const uint64_t layout = tunix_render_snapshot_layout(&view);
        CHECK(layout && !(view.image.flags & TU_RENDER_QUEUED_SNAPSHOT) &&
              view.image.width == width && view.image.height == height);
        if (!device) {
            CHECK(layout == TU_RENDER_LINEAR_V2 && view.plane.stride > width * 4);
            CHECK(view.image.ready.context > UINT32_MAX);
            struct tunix_render_allocation old;
            CHECK(ioctl(leaf, TU_RENDER_DESCRIBE, &old) < 0 && errno == ENOTSUP);
            CHECK(!check_linear_storage(view.image.provider));
        }
        CHECK(!reject_feedback(UINT64_MAX, layout));
        CHECK(!reject_feedback(view.image.provider, UINT32_C(1) << 31));
        CHECK(!open_screen(&s, view.image.provider, device));
        CHECK(s.renderer.context != view.image.ready.context && (s.renderer.imports & layout));
        CHECK(!sample(&s, leaf, layout, 0));
        close(leaf);
        // Exercise each contract independently, including a compositor that
        // only accepts completed images on a provider with queued snapshots.
        uint64_t common = s.renderer.imports & s.renderer.exports;
        CHECK(!close_screen(&s));
        CHECK(common & layout);
        while (common) {
            const uint64_t contract = common & -common;
            common &= common - 1;
            CHECK(contract <= UINT32_MAX);
            CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds));
            child = fork();
            CHECK(child >= 0);
            if (!child) {
                close(fds[0]);
                _exit(send_frames(fds[1], view.image.provider, contract));
            }
            close(fds[1]);
            CHECK(!open_screen(&s, view.image.provider, device));
            CHECK(!receive_frames(&s, fds[0], view.image.provider, contract));
            CHECK(waitpid(child, &status, 0) == child && !status);
            CHECK(!close_screen(&s));
        }
        printf("exchange: provider=%llu format=%x stride=%llu verified %u pixels\n",
               (unsigned long long)view.image.provider, view.image.format,
               (unsigned long long)view.plane.stride, width * height);
        CHECK(!setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1));
        CHECK(!open_screen(&s, 0, 0) && !s.renderer.provider && !close_screen(&s));
    }
    // An exact request may never silently resolve to the software fallback,
    // including when the caller has forced standalone software rendering.
    tunix_render_select(UINT64_MAX);
    EGLDisplay stale =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(!stale || !eglInitialize(stale, NULL, NULL));
    tunix_render_select(0);
    puts("Mesa provider exchange passed");
    return 0;
}
