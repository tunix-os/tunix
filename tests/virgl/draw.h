// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("FAIL line %d EGL=%x GL=%x\n", __LINE__, eglGetError(), glGetError());          \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

/** Render into a texture and verify every pixel. Caller owns a current GL
 * or GLES context. Compatibility desktop GL and GLES share these entry points. */
static int draw_texture(unsigned width, unsigned height, GLuint* result, int verify) {
    GLuint f, t[2];
    glGenFramebuffers(1, &f);
    glBindFramebuffer(GL_FRAMEBUFFER, f);
    glGenTextures(2, t);
    glBindTexture(GL_TEXTURE_2D, t[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t[0], 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    unsigned char color[] = {23, 137, 199, 255};
    glBindTexture(GL_TEXTURE_2D, t[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, color);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    const char* src[] = {"attribute vec2 p; void main(){gl_Position=vec4(p,0.,1.);}",
                         "#ifdef GL_ES\nprecision mediump float;\n#endif\n"
                         "uniform sampler2D s; void main(){gl_FragColor=texture2D(s,vec2(.5));}"};
    GLuint prog = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        glShaderSource(sh, 1, &src[i], NULL);
        glCompileShader(sh);
        glAttachShader(prog, sh);
    }
    glBindAttribLocation(prog, 0, "p");
    glLinkProgram(prog);
    glUseProgram(prog);
    float xy[] = {-1, -1, 3, -1, -1, 3};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, xy);
    glViewport(0, 0, width, height);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (verify) {
        unsigned char pixels[35][4];
        CHECK(width == 7 && height == 5);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        CHECK(!glGetError());
        for (int i = 0; i < 35; i++)
            CHECK(!memcmp(pixels[i], color, 4));
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glDisable(GL_BLEND);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        const unsigned char blended[] = {46, 255, 255, 255};
        for (unsigned i = 0; i < 35; ++i)
            CHECK(!memcmp(pixels[i], blended, 4));
        CHECK(glGetError() == GL_NO_ERROR);
    }
    *result = t[0];
    glDeleteProgram(prog);
    glDeleteTextures(1, t + 1);
    glDeleteFramebuffers(1, &f);
    return 0;
}

static int draw_and_readback(void) {
    GLuint texture;
    CHECK(!draw_texture(7, 5, &texture, 1));
    glDeleteTextures(1, &texture);
    return 0;
}
