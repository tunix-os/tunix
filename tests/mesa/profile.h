// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <EGL/egl.h>
#include "features.h"
#include <stdio.h>

/** Probe a fresh core profile independently of the legacy draw fixture.
 * Use dispatch from EGL so a host GLVND install and Tunix use the same path. */
static int probe_api(EGLDisplay d, EGLenum api, int major, int minor) {
    const int es = api == EGL_OPENGL_ES_API;
    const EGLint api_bit =
        es ? (major >= 3 ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_ES2_BIT) : EGL_OPENGL_BIT;
    const EGLint attrs[] = {EGL_RENDERABLE_TYPE, api_bit, EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLint n;
    EGLConfig config;
    EGLint ctx[] = {EGL_CONTEXT_MAJOR_VERSION,
                    major,
                    EGL_CONTEXT_MINOR_VERSION,
                    minor,
                    EGL_CONTEXT_OPENGL_PROFILE_MASK,
                    EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
                    EGL_NONE};
    if (es || major < 3)
        ctx[4] = EGL_NONE;
    if (!eglBindAPI(api) || !eglChooseConfig(d, attrs, &config, 1, &n) || !n)
        return 0;
    EGLContext c = eglCreateContext(d, config, EGL_NO_CONTEXT, ctx);
    if (!c) {
        eglGetError();
        return 0;
    }
    // Failure to make a successfully created context current is a driver
    // error. Only unavailable versions should fall back to a legacy probe.
    if (eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, c)) {
        printf("VA %s version=%s shading=%s renderer=%s\n", es ? "GLES" : "GL",
               glGetString(GL_VERSION), glGetString(GL_SHADING_LANGUAGE_VERSION),
               glGetString(GL_RENDERER));
        if (major >= 3) {
            GLint layers = 0, samples = 0, targets = 0, size3d = 0, blocks = 0;
            glGetIntegerv(GL_MAX_ARRAY_TEXTURE_LAYERS, &layers);
            glGetIntegerv(GL_MAX_SAMPLES, &samples);
            glGetIntegerv(GL_MAX_DRAW_BUFFERS, &targets);
            glGetIntegerv(GL_MAX_3D_TEXTURE_SIZE, &size3d);
            glGetIntegerv(GL_MAX_VERTEX_UNIFORM_BLOCKS, &blocks);
            printf("VA %s layers=%d samples=%d targets=%d size3d=%d blocks=%d\n",
                   es ? "GLES" : "GL", layers, samples, targets, size3d, blocks);
            if (probe_features(es, samples)) {
                puts("VA feature probe failed");
                exit(1);
            }
        }
        if (eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT) &&
            eglDestroyContext(d, c))
            return 1;
    }
    fprintf(stderr, "VA profile %d.%d current/retirement error: %x\n", major, minor, eglGetError());
    exit(EXIT_FAILURE);
}

static void probe_profiles(EGLDisplay d) {
    if ((!probe_api(d, EGL_OPENGL_ES_API, 3, 0) && !probe_api(d, EGL_OPENGL_ES_API, 2, 0)) ||
        (!probe_api(d, EGL_OPENGL_API, 3, 3) && !probe_api(d, EGL_OPENGL_API, 2, 1)) ||
        !eglBindAPI(EGL_OPENGL_ES_API)) {
        fputs("VA missing usable GL or GLES context\n", stderr);
        exit(EXIT_FAILURE);
    }
}
