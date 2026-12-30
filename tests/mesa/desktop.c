// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define GL_GLEXT_PROTOTYPES
#include <GL/glcorearb.h>
#include <stdio.h>
#include <stdlib.h>
#if defined(__tunix__) || defined(LX_RENDER)
#include <dlfcn.h>
#endif

/* The X server and desktop applications update subrectangles from padded
 * BGRA images. Vary the row width to cover both half and partial vectors.
 * Check the untouched border too, including alpha on RGB-only storage. */
static int probe_packed_updates(GLenum format) {
    enum { pitch = 341, rows = 221, width = 333, height = 217 };

    GLuint* src = malloc(pitch * rows * sizeof(*src));
    GLuint* out = malloc(width * height * sizeof(*out));
    if (!src || !out) {
        free(src);
        free(out);
        return 1;
    }
    for (unsigned i = 0; i < pitch * rows; ++i)
        src[i] = 0x5ac3b291u + i * 0x7acf435du;

    int error = 0;
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, format, width, height);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch);
    for (unsigned test = 0; test < 2; ++test) {
        const unsigned cols = 324 + test, count = height - 4;
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, src);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 3, 2, cols, count, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV,
                        src + 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, out);
        if (glGetError() != GL_NO_ERROR) {
            error = 1;
            break;
        }
        for (unsigned y = 0; y < height; ++y) {
            for (unsigned x = 0; x < width; ++x) {
                GLuint expected = src[y * pitch + x];
                if (x >= 3 && x < 3 + cols && y >= 2 && y < 2 + count) {
                    const GLuint v = src[(y - 2) * pitch + x - 3 + 1];
                    expected = (v & 0xff00ff00u) | ((v & 255) << 16) | ((v >> 16) & 255);
                }
                if (format == GL_RGB8)
                    expected |= 0xff000000u;
                if (out[y * width + x] != expected) {
                    printf("GL format %x width %u at (%u,%u): %08x expected %08x\n", format, cols,
                           x, y, out[y * width + x], expected);
                    error = 1;
                    goto done;
                }
            }
        }
    }
done:
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glDeleteTextures(1, &texture);
    free(src);
    free(out);
    return error;
}

// Keep the actual linked desktop entry points separate from GLES headers.
// This also exercises the ARB and NV aliases in Mesa's dispatch generator.
int probe_desktop(void) {
    if (probe_packed_updates(GL_RGB8) || probe_packed_updates(GL_RGBA8))
        return 1;
    puts("GL BGRA updates, padded rows and alpha passed");

    // glslang -G -g0 specialize.comp
    // #version 460 core
    // layout(local_size_x = 1) in;
    // layout(constant_id = 0) const uint scale = 1u;
    // layout(std430, binding = 0) buffer Data { uint value[]; };
    // void main() { value[gl_GlobalInvocationID.x] *= scale; }
    static const GLuint module[] = {
        0x07230203, 0x00010000, 0x0008000b, 0x0000001c, 0x00000000, 0x00020011, 0x00000001,
        0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
        0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000,
        0x0000000f, 0x00060010, 0x00000004, 0x00000011, 0x00000001, 0x00000001, 0x00000001,
        0x00040047, 0x00000007, 0x00000006, 0x00000004, 0x00030047, 0x00000008, 0x00000003,
        0x00050048, 0x00000008, 0x00000000, 0x00000023, 0x00000000, 0x00040047, 0x0000000a,
        0x00000021, 0x00000000, 0x00040047, 0x0000000a, 0x00000022, 0x00000000, 0x00040047,
        0x0000000f, 0x0000000b, 0x0000001c, 0x00040047, 0x00000014, 0x00000001, 0x00000000,
        0x00040047, 0x0000001b, 0x0000000b, 0x00000019, 0x00020013, 0x00000002, 0x00030021,
        0x00000003, 0x00000002, 0x00040015, 0x00000006, 0x00000020, 0x00000000, 0x0003001d,
        0x00000007, 0x00000006, 0x0003001e, 0x00000008, 0x00000007, 0x00040020, 0x00000009,
        0x00000002, 0x00000008, 0x0004003b, 0x00000009, 0x0000000a, 0x00000002, 0x00040015,
        0x0000000b, 0x00000020, 0x00000001, 0x0004002b, 0x0000000b, 0x0000000c, 0x00000000,
        0x00040017, 0x0000000d, 0x00000006, 0x00000003, 0x00040020, 0x0000000e, 0x00000001,
        0x0000000d, 0x0004003b, 0x0000000e, 0x0000000f, 0x00000001, 0x0004002b, 0x00000006,
        0x00000010, 0x00000000, 0x00040020, 0x00000011, 0x00000001, 0x00000006, 0x00040032,
        0x00000006, 0x00000014, 0x00000001, 0x00040020, 0x00000015, 0x00000002, 0x00000006,
        0x0004002b, 0x00000006, 0x0000001a, 0x00000001, 0x0006002c, 0x0000000d, 0x0000001b,
        0x0000001a, 0x0000001a, 0x0000001a, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
        0x00000003, 0x000200f8, 0x00000005, 0x00050041, 0x00000011, 0x00000012, 0x0000000f,
        0x00000010, 0x0004003d, 0x00000006, 0x00000013, 0x00000012, 0x00060041, 0x00000015,
        0x00000016, 0x0000000a, 0x0000000c, 0x00000013, 0x0004003d, 0x00000006, 0x00000017,
        0x00000016, 0x00050084, 0x00000006, 0x00000018, 0x00000017, 0x00000014, 0x00060041,
        0x00000015, 0x00000019, 0x0000000a, 0x0000000c, 0x00000013, 0x0003003e, 0x00000019,
        0x00000018, 0x000100fd, 0x00010038,
    };
    GLuint id = 0, scale = 7, buffer, initial[] = {1, 10, 111, 12345}, value[4] = {0};
    GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderBinary(1, &shader, GL_SHADER_BINARY_FORMAT_SPIR_V, module, sizeof(module));
    glSpecializeShader(shader, "main", 1, &id, &scale);
    GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked) {
        glCreateBuffers(1, &buffer);
        glNamedBufferStorage(buffer, sizeof(initial), initial, 0);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffer);
        glUseProgram(program);
        glDispatchCompute(4, 1, 1);
        glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
        glTextureBarrier();
        glGetNamedBufferSubData(buffer, 0, sizeof(value), value);
        glUseProgram(0);
        glDeleteBuffers(1, &buffer);
    }
    glDeleteProgram(program);
    glDeleteShader(shader);
    GLenum error = glGetError();
    for (unsigned i = 0; i < 4; ++i) {
        if (!linked || error || value[i] != initial[i] * scale) {
            printf("SPIR-V link=%d GL=%x result[%u]=%u\n", linked, error, i, value[i]);
            return 1;
        }
    }
#if defined(__tunix__) || defined(LX_RENDER)
    // Applications linked against either SONAME must see one current
    // context. Test the second library by handle to avoid ELF interposition.
    void* lib = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    PFNGLGETSTRINGPROC get = lib ? (PFNGLGETSTRINGPROC)dlsym(lib, "glGetString") : NULL;
    if (!get || get(GL_RENDERER) != glGetString(GL_RENDERER) || !dlsym(lib, "glSpecializeShader") ||
        dlclose(lib))
        return 1;
#endif
    puts("VA GL 4.6 SPIR-V specialization and DSA passed");
    return 0;
}
