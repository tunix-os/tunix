// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/egltunix_render.h>
#include <fcntl.h>
#include <stdbool.h>
#include <tunix/render_image.h>
#include <tunix/render_selection.h>

/** Initialize a compositor EGLDisplay on the output's exact render incarnation.
 * Check the actual screen too, since EGL may reuse an initialized display.
 * The caller terminates any returned display, including on setup failure. */
static inline bool renderer_open(EGLDisplay* display, uint64_t provider,
                                 struct tunix_render_provider* info) {
    const uint64_t previous = tunix_render_select(provider);
    *display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    const EGLBoolean initialized =
        *display != EGL_NO_DISPLAY && eglInitialize(*display, NULL, NULL);
    tunix_render_select(previous);
    return initialized && eglQueryTunixRendererTUNIX(*display, info) && provider &&
           info->provider == provider && (info->flags & TU_RENDER_ACCELERATED) &&
           eglBindAPI(EGL_OPENGL_ES_API);
}

/** The Wayland manager accepts images for sampling. The monitor's narrower
 * scanout requirements apply only to the final frame or a direct presentation. */
static inline uint32_t renderer_imports(const struct tunix_render_provider* info) {
    return (uint32_t)(info->imports &
                      (TU_RENDER_BGRA8_V1 | TU_RENDER_PRIVATE_COLOR_ACQUIRE | TU_RENDER_LINEAR_V2));
}

/** Check a kernel description without binding the image to a GPU context.
 * The caller must retain the leaf. Description alone never authorizes a read. */
static inline bool renderer_accepts(const struct tunix_render_provider* info, int limit,
                                    const struct tunix_render_single* view) {
    return view->image.provider == info->provider && limit > 0 &&
           view->image.width <= (uint32_t)limit && view->image.height <= (uint32_t)limit &&
           (tunix_render_snapshot_layout(view) & renderer_imports(info));
}

/** Import a borrowed snapshot FD. On success Mesa has checked the producer,
 * completion and layout. Retain the same description for direct scanout. */
static inline EGLImage renderer_import(EGLDisplay display, const struct tunix_render_provider* info,
                                       int fd, int limit, struct tunix_render_single* view) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC))
        return EGL_NO_IMAGE;
    EGLImage image = eglImportTunixSnapshotTUNIX(display, fd, view);
    if (image != EGL_NO_IMAGE && !renderer_accepts(info, limit, view)) {
        eglDestroyImage(display, image);
        return EGL_NO_IMAGE;
    }
    return image;
}
