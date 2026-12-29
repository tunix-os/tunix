// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <GLES3/gl32.h>
#include <stdlib.h>

/* Run the same probes on both guests. Read back GPU results rather than
 * accepting a version string, an extension bit or a successful submit. */
static int probe_small_uploads(void) {
    // Repeated uploads can move from the deferred path to rotating DMA
    // slots. Reuse and overwrite the CPU buffer immediately, revisit each
    // strip, then check the last writer of every pixel without glFinish.
    enum { width = 131, rows = 13, strips = 23, words = width * rows };

    GLuint source[words], texture, fb;
    GLuint* result = malloc(strips * sizeof(source));
    CHECK(result);
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, width, rows * strips);
    for (GLuint pass = 0; pass < 4; ++pass) {
        for (GLuint strip = 0; strip < strips; ++strip) {
            for (GLuint i = 0; i < words; ++i)
                source[i] = 0xff000000u | ((pass * strips + strip) * words + i);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, strip * rows, width, rows, GL_RGBA,
                            GL_UNSIGNED_BYTE, source);
        }
        glFlush();
    }
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glReadPixels(0, 0, width, rows * strips, GL_RGBA, GL_UNSIGNED_BYTE, result);
    CHECK(glGetError() == GL_NO_ERROR);
    for (GLuint i = 0; i < strips * words; ++i)
        CHECK(result[i] == (0xff000000u | (3 * strips * words + i)));
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &texture);
    free(result);
    return 0;
}

static int probe_layers(GLenum target) {
    GLuint tex, fb;
    glGenTextures(1, &tex);
    glBindTexture(target, tex);
    glTexStorage3D(target, 4, GL_RGBA8, 542, 534, target == GL_TEXTURE_3D ? 8 : 4);

    // Odd mip dimensions and a rectangle crossing a transfer-lane boundary.
    const unsigned w = 263, h = 259, count = 2 * w * h;
    GLuint* data = malloc(count * sizeof(*data));
    CHECK(data);
    for (unsigned i = 0; i < count; i++)
        data[i] = 0xff000000u | i;
    glTexSubImage3D(target, 1, 2, 4, 1, w, h, 2, GL_RGBA, GL_UNSIGNED_BYTE, data);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    GLuint* pixels = malloc(w * h * sizeof(*pixels));
    CHECK(pixels);
    for (int layer = 1; layer <= 2; ++layer) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, 1, layer);
        CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        glReadPixels(2, 4, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        CHECK(glGetError() == GL_NO_ERROR);
        CHECK(!memcmp(pixels, data + (layer - 1) * w * h, w * h * sizeof(*pixels)));
    }
    free(data);
    free(pixels);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &tex);
    return 0;
}

/* A large subrectangle must survive both a mapped pixel lane and the
 * smaller tiled fallback. Neither direction can assume tightly packed rows. */
static int probe_pixels(void) {
    const unsigned width = 997, height = 925, stride = 1029;
    const size_t words = (size_t)stride * height;
    GLuint* source = malloc(words * sizeof(*source));
    GLuint* result = calloc(words, sizeof(*result));
    CHECK(source && result);
    for (size_t i = 0; i < words; ++i)
        source[i] = 0xff000000u | i;
    GLuint texture, fb;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1024, 1024);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 7, 43, width, height, GL_RGBA, GL_UNSIGNED_BYTE, source);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glPixelStorei(GL_PACK_ROW_LENGTH, stride);
    glReadPixels(7, 43, width, height, GL_RGBA, GL_UNSIGNED_BYTE, result);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    CHECK(glGetError() == GL_NO_ERROR);
    for (size_t i = 0; i < words; ++i)
        CHECK(result[i] == (i % stride < width ? source[i] : 0));
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &texture);
    free(source);
    free(result);
    return 0;
}

static int probe_msaa(void) {
    GLuint fb[2], rb[3];
    glGenFramebuffers(2, fb);
    glGenRenderbuffers(3, rb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb[0]);
    for (int i = 0; i < 2; ++i) {
        glBindRenderbuffer(GL_RENDERBUFFER, rb[i]);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, 4, i ? GL_DEPTH24_STENCIL8 : GL_RGBA8, 23,
                                         17);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER,
                                  i ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0,
                                  GL_RENDERBUFFER, rb[i]);
    }
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb[1]);
    glBindRenderbuffer(GL_RENDERBUFFER, rb[2]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 23, 17);
    glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb[2]);
    glBlitFramebuffer(0, 0, 23, 17, 0, 0, 23, 17, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fb[1]);
    GLuint buf;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buf);
    glBufferData(GL_PIXEL_PACK_BUFFER, 23 * 17 * 4, NULL, GL_STREAM_READ);
    glReadPixels(0, 0, 23, 17, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    CHECK(sync);
    GLenum result = glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
    CHECK(result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED);
    glDeleteSync(sync);
    const GLuint* rgb = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 23 * 17 * 4, GL_MAP_READ_BIT);
    CHECK(rgb);
    for (unsigned i = 0; i < 23 * 17; ++i)
        CHECK(rgb[i] == 0xff00ff00);
    CHECK(glUnmapBuffer(GL_PIXEL_PACK_BUFFER));
    glDeleteBuffers(1, &buf);
    glDeleteRenderbuffers(3, rb);
    glDeleteFramebuffers(2, fb);
    CHECK(glGetError() == GL_NO_ERROR);
    return 0;
}

/* At the advertised texture limit a single row can be wider than the
 * command lane. Exercise all columns, including the final partial tile. */
static int probe_wide_rows(void) {
    GLint width = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &width);
    CHECK(width > 7);
    const size_t count = (size_t)width * 3 * 4;
    GLuint* pixels = malloc(count * sizeof(*pixels));
    CHECK(pixels);
    for (size_t i = 0; i < count; ++i)
        pixels[i] = (GLuint)i ^ 0xaca58942u;
    GLuint tex, fb;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32UI, width, 3);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, 3, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
    // Preserve guards on both sides of the middle row. A power-of-two
    // width alone can hide a short final tile or an ignored X offset.
    const size_t first = ((size_t)width + 3) * 4;
    const size_t end = ((size_t)width * 2 - 4) * 4;
    for (size_t i = first; i < end; ++i)
        pixels[i] = ~pixels[i];
    glTexSubImage2D(GL_TEXTURE_2D, 0, 3, 1, width - 7, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT,
                    pixels + first);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    memset(pixels, 0, count * sizeof(*pixels));
    glReadPixels(0, 0, width, 3, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
    CHECK(glGetError() == GL_NO_ERROR);
    for (size_t i = 0; i < count; ++i) {
        const GLuint value = (GLuint)i ^ 0xaca58942u;
        CHECK(pixels[i] == (i >= first && i < end ? ~value : value));
    }
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &tex);
    free(pixels);
    printf("VA wide texture rows passed width=%d\n", width);
    return 0;
}

static GLuint compile_stage(GLuint prog, GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        printf("shader %x failed: %s\n", type, log);
    }
    glAttachShader(prog, shader);
    glDeleteShader(shader);
    return ok;
}

/* One declared output need not target draw buffer zero. This hits the same
 * shader linkage as WebGL's indexed color masks, independently of Gecko. */
static int probe_fragment_location(void) {
    const GLuint prog = glCreateProgram();
    CHECK(compile_stage(prog, GL_VERTEX_SHADER,
                        "#version 300 es\nlayout(location=0) in vec4 attr;out vec4 value;"
                        "void main(){value=attr;gl_Position=vec4(0,0,0,1);gl_PointSize=1.;}"));
    CHECK(compile_stage(prog, GL_FRAGMENT_SHADER,
                        "#version 300 es\nprecision highp float;in vec4 value;"
                        "layout(location=1) out vec4 color;void main(){color=value;}"));
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    CHECK(ok && glGetFragDataLocation(prog, "color") == 1);

    GLuint fb, rb;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 1, 1);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_RENDERBUFFER, rb);
    const GLenum targets[] = {GL_NONE, GL_COLOR_ATTACHMENT1};
    glDrawBuffers(2, targets);
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    const GLfloat clear[4] = {0};
    glClearBufferfv(GL_COLOR, 1, clear);
    glUseProgram(prog);
    // Current attributes require a private vertex upload even without a VBO.
    glDisableVertexAttribArray(0);
    glVertexAttrib4f(0, 1, 0, 1, 1);
    glViewport(0, 0, 1, 1);
    glDrawArrays(GL_POINTS, 0, 1);
    GLubyte pixel[4] = {0};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(pixel[0] == 255 && !pixel[1] && pixel[2] == 255 && pixel[3] == 255);
    glUseProgram(0);
    glDeleteProgram(prog);
    glDeleteRenderbuffers(1, &rb);
    glDeleteFramebuffers(1, &fb);
    return 0;
}

static int probe_feedback(void) {
    GLuint fb, rb;
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 8, 8);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    const GLuint prog = glCreateProgram();
    CHECK(compile_stage(prog, GL_VERTEX_SHADER,
                        "#version 300 es\nlayout(std140) uniform Input { uvec4 payload; };"
                        "flat out uint value; void main(){ gl_Position=vec4(0,0,0,1);"
                        "value=payload.x+uint(gl_VertexID)+uint(gl_InstanceID)*3u; }"));
    CHECK(compile_stage(
        prog, GL_FRAGMENT_SHADER,
        "#version 300 es\nprecision highp float; out vec4 c; void main(){ c=vec4(1); }"));
    const char* varying = "value";
    glTransformFeedbackVaryings(prog, 1, &varying, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    CHECK(ok);
    glUseProgram(prog);
    GLuint queries[2], buffers[2], tf;
    glGenBuffers(2, buffers);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, buffers[0]);
    const GLuint payload[] = {42, 0, 0, 0};
    glBufferData(GL_UNIFORM_BUFFER, sizeof payload, payload, GL_STATIC_DRAW);
    glUniformBlockBinding(prog, glGetUniformBlockIndex(prog, "Input"), 0);
    glGenTransformFeedbacks(1, &tf);
    glBindTransformFeedback(GL_TRANSFORM_FEEDBACK, tf);
    glBindBufferBase(GL_TRANSFORM_FEEDBACK_BUFFER, 0, buffers[1]);
    glBufferData(GL_TRANSFORM_FEEDBACK_BUFFER, 6 * sizeof(GLuint), NULL, GL_DYNAMIC_READ);
    glGenQueries(2, queries);
    glEnable(GL_RASTERIZER_DISCARD);
    for (unsigned n = 1; n <= 2; ++n) {
        glBeginQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN, queries[0]);
        glBeginTransformFeedback(GL_TRIANGLES);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 3, n);
        glEndTransformFeedback();
        glEndQuery(GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN);
        GLuint result = 0;
        glGetQueryObjectuiv(queries[0], GL_QUERY_RESULT, &result);
        CHECK(glGetError() == GL_NO_ERROR);
        printf("VA feedback %u primitives=%u\n", n, result);
        CHECK(result == n);
    }
    glDisable(GL_RASTERIZER_DISCARD);
    const GLuint* values =
        glMapBufferRange(GL_TRANSFORM_FEEDBACK_BUFFER, 0, 6 * sizeof(GLuint), GL_MAP_READ_BIT);
    CHECK(values);
    for (unsigned i = 0; i < 6; i++)
        CHECK(values[i] == 42 + i);
    CHECK(glUnmapBuffer(GL_TRANSFORM_FEEDBACK_BUFFER));
    glDeleteQueries(2, queries);
    glDeleteRenderbuffers(1, &rb);
    glDeleteFramebuffers(1, &fb);
    glDeleteTransformFeedbacks(1, &tf);
    glDeleteBuffers(2, buffers);
    glUseProgram(0);
    glDeleteProgram(prog);
    CHECK(glGetError() == GL_NO_ERROR);
    return 0;
}

static int probe_compute(int es) {
    const GLuint prog = glCreateProgram();
#define KERNEL                                                                                     \
    "layout(local_size_x=8) in; layout(std430,binding=0) buffer Result { uint words[]; };"         \
    "void main(){ uint i=gl_GlobalInvocationID.x; words[i]=i*i+7u; }"
    CHECK(compile_stage(prog, GL_COMPUTE_SHADER,
                        es ? "#version 310 es\n" KERNEL : "#version 430\n" KERNEL));
#undef KERNEL
    glLinkProgram(prog);
    glUseProgram(prog);
    GLuint buf[2];
    const unsigned count = 131072;
    glGenBuffers(2, buf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf[0]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, count * sizeof(GLuint), NULL, GL_DYNAMIC_READ);
    glBindBuffer(GL_DISPATCH_INDIRECT_BUFFER, buf[1]);
    const GLuint groups[] = {count / 8, 1, 1};
    glBufferData(GL_DISPATCH_INDIRECT_BUFFER, sizeof groups, groups, GL_STATIC_DRAW);
    glDispatchComputeIndirect(0);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    CHECK(glGetError() == GL_NO_ERROR);
    const GLuint* words =
        glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, count * sizeof(GLuint), GL_MAP_READ_BIT);
    CHECK(words);
    for (GLuint i = 0; i < count; ++i)
        CHECK(words[i] == i * i + 7u);
    CHECK(glUnmapBuffer(GL_SHADER_STORAGE_BUFFER));
    glDeleteBuffers(2, buf);
    glUseProgram(0);
    glDeleteProgram(prog);
    CHECK(glGetError() == GL_NO_ERROR);
    return 0;
}

static int probe_storage(void) {
    // Deliberately use a non-page multiple. Both directions cross the last
    // page and operate through one persistent mapping over several fences.
    typedef void (*Storage)(GLenum, GLsizeiptr, const void*, GLbitfield);
    Storage storage = (Storage)eglGetProcAddress("glBufferStorage");
    CHECK(storage);
    const GLuint count = 65537;
    const GLbitfield persistent = 0x0040, coherent = 0x0080;
    const GLbitfield access = GL_MAP_READ_BIT | GL_MAP_WRITE_BIT | persistent | coherent;
    const GLuint prog = glCreateProgram();
    CHECK(compile_stage(
        prog, GL_COMPUTE_SHADER,
        "#version 440\nlayout(local_size_x=32) in; layout(std430,binding=0) buffer B { uint x[]; };"
        "void main(){ uint i=gl_GlobalInvocationID.x; if (i<x.length()) x[i]+=i+1u; }"));
    glLinkProgram(prog);
    glUseProgram(prog);
    for (int round = 0; round < 3; ++round) {
        GLuint buf;
        glGenBuffers(1, &buf);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buf);
        storage(GL_SHADER_STORAGE_BUFFER, count * 4, NULL, access);
        CHECK(glGetError() == GL_NO_ERROR);
        volatile GLuint* data = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, count * 4, access);
        CHECK(data);
        for (unsigned n = 0; n < 3; ++n) {
            for (GLuint i = 0; i < count; ++i)
                data[i] = i + n;
            glDispatchCompute((count + 31) / 32, 1, 1);
            glMemoryBarrier(0x4000); // GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT
            glFinish();
            for (GLuint i = 0; i < count; ++i)
                CHECK(data[i] == 2 * i + n + 1);
        }
        CHECK(glUnmapBuffer(GL_SHADER_STORAGE_BUFFER));
        glDeleteBuffers(1, &buf);
        CHECK(glGetError() == GL_NO_ERROR);
    }
    glUseProgram(0);
    glDeleteProgram(prog);
    return 0;
}

int probe_desktop(void);

static int probe_features(int es, GLint samples) {
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major);
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if (es) {
        CHECK(!probe_small_uploads());
        puts("VA repeated texture uploads passed");
        CHECK(!probe_layers(GL_TEXTURE_3D));
        CHECK(!probe_layers(GL_TEXTURE_2D_ARRAY));
        puts("VA layers passed");
        CHECK(!probe_pixels());
        puts("VA strided pixel transfers passed");
        CHECK(!probe_wide_rows());
        if (samples >= 4) {
            CHECK(!probe_msaa());
            puts("VA MSAA and sync passed");
        }
        CHECK(!probe_fragment_location());
        puts("VA nonzero fragment output passed");
        CHECK(!probe_feedback());
        puts("VA feedback and queries passed");
    }
    if (major * 10 + minor >= (es ? 31 : 43)) {
        CHECK(!probe_compute(es));
        puts("VA compute and indirect passed");
    }
    if (!es && major * 10 + minor >= 44) {
        CHECK(!probe_storage());
        puts("VA coherent storage passed");
        if (major * 10 + minor >= 46)
            CHECK(!probe_desktop());
    }
    return 0;
}
