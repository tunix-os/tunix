// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <gbm.h>
#include "draw.h"
#include "profile.h"
#include "throughput.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    struct gbm_device* g = gbm_create_device(open("/dev/dri/renderD128", O_RDWR));
    CHECK(g);
    EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, g, NULL);
    CHECK(eglInitialize(d, NULL, NULL));
    probe_profiles(d);
    if (argc == 2 && !strcmp(argv[1], "--benchmark"))
        CHECK(!benchmark_gl(d));
    EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE}, n;
    EGLConfig cfg;
    CHECK(eglChooseConfig(d, attrs, &cfg, 1, &n) && n);
    EGLint ca[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext c = eglCreateContext(d, cfg, EGL_NO_CONTEXT, ca);
    CHECK(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c));
    printf("GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s EGL=%s\n", glGetString(GL_VENDOR),
           glGetString(GL_RENDERER), glGetString(GL_VERSION), eglQueryString(d, EGL_VERSION));
    CHECK(strstr((char*)glGetString(GL_RENDERER), "virgl"));
    CHECK(!draw_and_readback());
    puts("VIRGL_TEXTURE_PASS");
    return 0;
}
