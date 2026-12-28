// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <time.h>

/** Keep both guests on the same GLES API, user FBO and shader. Account through
 * completion, including the final drain. Only latency serializes every draw.
 * Report raw batches so the host can recalculate medians and tail percentiles. */
static uint64_t benchmark_ns(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now))
        abort();
    return (uint64_t)now.tv_sec * 1000000000u + now.tv_nsec;
}

static int benchmark_gl(EGLDisplay display) {
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig cfg;
    EGLint count;
    CHECK(eglBindAPI(EGL_OPENGL_ES_API));
    CHECK(eglChooseConfig(display, attrs, &cfg, 1, &count) && count);
    EGLContext ctx = eglCreateContext(display, cfg, EGL_NO_CONTEXT, version);
    CHECK(ctx && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    // The launching fixture verifies the renderer independently of the workload.
    CHECK(glGetString(GL_RENDERER));
    const char* source[] = {
        "#version 300 es\n"
        "void main(){vec2 p = vec2(gl_VertexID == 1 ? 3. : -1., gl_VertexID == 2 ? 3. : -1.);"
        "gl_Position=vec4(p,0.,1.);}",
        "#version 300 es\nprecision highp float; uniform highp sampler2D tex; out vec4 color;"
        "void main(){color=texelFetch(tex,ivec2(gl_FragCoord.xy),0);}"};
    GLuint program = glCreateProgram();
    for (int i = 0; i < 2; ++i) {
        GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(sh, 1, &source[i], NULL);
        glCompileShader(sh);
        glAttachShader(program, sh);
        glDeleteShader(sh);
    }
    glLinkProgram(program);
    GLint linked;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    glUseProgram(program);

    enum { side = 1024, bytes = side * side * 4 };

    uint32_t* pixels = malloc(bytes);
    uint32_t* readback = malloc(bytes);
    CHECK(pixels && readback);
    for (unsigned i = 0; i < side * side; ++i)
        pixels[i] = 0xff000000u | (i * 0x9e3779b9u & 0x00ffffffu);
    GLuint fb, textures[2];
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenTextures(2, textures);
    for (int i = 0; i < 2; ++i) {
        glBindTexture(GL_TEXTURE_2D, textures[i]);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, side, side);
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

    enum { ROUND_TRIP, STREAM, BATCH, FILL, UPLOAD, READBACK, MIXED };

    const struct {
        const char* label;
        unsigned operations;
        unsigned size;
    } cases[] = {{"finish", 128, 32}, {"flush", 512, 32},  {"draw", 8192, 32},
                 {"fill", 128, side}, {"upload", 8, side}, {"readback", 8, side},
                 {"mixed", 8, side}};

    for (unsigned k = 0; k < sizeof(cases) / sizeof(*cases); ++k) {
        unsigned n = cases[k].operations;
        glViewport(0, 0, cases[k].size, cases[k].size);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        for (unsigned pass = 0; pass <= 11; ++pass) {
            glFinish();
            CHECK(glGetError() == GL_NO_ERROR);
            uint64_t cpu = benchmark_ns(CLOCK_PROCESS_CPUTIME_ID);
            uint64_t start = benchmark_ns(CLOCK_MONOTONIC);
            for (unsigned i = 0; i < n; ++i) {
                // Mixed batches switch resources and direction every frame.
                // A dependent draw and read make each new pixel observable.
                if (k == UPLOAD || k == MIXED) {
                    ++pixels[0];
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE,
                                    pixels);
                }
                if (k != UPLOAD && k != READBACK) {
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    if (k == ROUND_TRIP)
                        glFinish();
                    if (k == STREAM)
                        glFlush();
                }
                if (k == READBACK || k == MIXED) {
                    glReadPixels(0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, readback);
                    if (k == MIXED)
                        CHECK(readback[0] == pixels[0]);
                }
            }
            glFinish();
            uint64_t elapsed = benchmark_ns(CLOCK_MONOTONIC) - start;
            cpu = benchmark_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
            if (k == UPLOAD)
                glDrawArrays(GL_TRIANGLES, 0, 3);
            if (k != READBACK && k != MIXED)
                glReadPixels(0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, readback);
            CHECK(glGetError() == GL_NO_ERROR && elapsed);
            for (unsigned y = 0; y < cases[k].size; ++y)
                CHECK(!memcmp(pixels + side * y, readback + side * y, cases[k].size * 4));
            if (pass)
                printf("mesa timing workload=%s sample=%u count=%u size=%u ns=%llu cpu_ns=%llu\n",
                       cases[k].label, pass, n, cases[k].size, (unsigned long long)elapsed,
                       (unsigned long long)cpu);
        }
    }
    free(readback);
    free(pixels);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(2, textures);
    glDeleteProgram(program);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, ctx));
    return 0;
}
