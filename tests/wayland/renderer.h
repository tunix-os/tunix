// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdbool.h>
#include <GLES2/gl2.h>
#ifdef __tunix__
#include <EGL/egltunix_render.h>
#include <tunix/render_provider.h>
#else
#include <stdlib.h>
#include <string.h>
#endif

// Check the screen actually executing this workload. A compositor can be
// accelerated even if a client has fallen back to a software context.
static inline bool accelerated_context(void) {
    const char* name = (const char*)glGetString(GL_RENDERER);
    if (!name || !*name)
        return false;
#ifdef __tunix__
    struct tunix_render_provider info;
    return eglQueryTunixRendererTUNIX(eglGetCurrentDisplay(), &info) && info.provider &&
           (info.flags & TU_RENDER_ACCELERATED);
#else
    // The Linux comparison guest has no Tunix renderer descriptor. Its
    // harness supplies the expected renderer for this particular VM.
    const char* expected = getenv("LATENCY_GPU_RENDERER");
    return expected && *expected && strstr(name, expected);
#endif
}
