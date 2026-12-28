// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Unaware of Tunix or DRM descriptors. Use the public EGL API with the
// same texture, blend and every-pixel checks as the native Mesa fixture.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdlib.h>
#include <string.h>
#include <x86gprintrin.h>
#include "../mesa/draw.h"
#include "../mesa/profile.h"

int main(void) {
    EGLDisplay display =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint major, minor;
    CHECK(display && eglInitialize(display, &major, &minor));
    CHECK(major == 1 && minor >= 5);
    // Exercise coherent buffers through the same Gallium entry points
    // as a native client, then re-enter the legacy contexts below.
    probe_profiles(display);
    const EGLenum apis[] = {EGL_OPENGL_ES_API, EGL_OPENGL_API};
    for (unsigned i = 0; i < sizeof(apis) / sizeof(apis[0]); ++i) {
        const int gles = apis[i] == EGL_OPENGL_ES_API;
        EGLint attributes[] = {EGL_RENDERABLE_TYPE, gles ? EGL_OPENGL_ES2_BIT : EGL_OPENGL_BIT,
                               EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
        EGLConfig config;
        EGLint count;
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        CHECK(eglBindAPI(apis[i]));
        CHECK(eglChooseConfig(display, attributes, &config, 1, &count) && count);
        EGLContext context =
            eglCreateContext(display, config, EGL_NO_CONTEXT, gles ? version : NULL);
        CHECK(context && eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
        const char* renderer = (const char*)glGetString(GL_RENDERER);
        CHECK(renderer);
        printf("Linux EGL: %s renderer: %s\n", gles ? "GLES" : "GL", renderer);
        CHECK(!draw_and_readback() && _get_ssp());
        CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
        CHECK(eglDestroyContext(display, context));
    }
    CHECK(eglTerminate(display) && eglReleaseThread());
    puts("Linux EGL: texture, blend and readback passed");
    return 0;
}
