// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise DRI3 independently of the Mesa X11 loader. The client renders
// offscreen and passes a completed image to Xwayland through standard XCB.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <EGL/egltunix_render.h>
#include <GLES2/gl2.h>
#include <X11/xshmfence.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <tunix/render_image.h>
#include <tunix/render_selection.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/sync.h>

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            dprintf(2, "X11 Present failed at %d %s errno=%d EGL=%x GL=%x\n", __LINE__,            \
                    #condition, errno, eglGetError(), glGetError());                               \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

enum { Width = 427, Height = 293, Color = 0x294ade };

static xcb_connection_t* conn;
static xcb_screen_t* screen;
static xcb_window_t window;

static void checked(xcb_void_cookie_t request, int reject) {
    xcb_generic_error_t* err = xcb_request_check(conn, request);
    if (err && !reject)
        fprintf(stderr, "X error %d request %d.%d\n", err->error_code, err->major_code,
                err->minor_code);
    CHECK(!!err == reject && !xcb_connection_has_error(conn));
    free(err);
}

static struct tunix_render_provider discover(void) {
    xcb_dri3_query_version_reply_t* version =
        xcb_dri3_query_version_reply(conn, xcb_dri3_query_version(conn, 1, 4), NULL);
    CHECK(version && version->major_version == 1 && version->minor_version == 2);
    free(version);
    xcb_dri3_open_reply_t* opened =
        xcb_dri3_open_reply(conn, xcb_dri3_open(conn, screen->root, XCB_NONE), NULL);
    CHECK(opened && opened->nfd == 1);
    int fd = *xcb_dri3_open_reply_fds(conn, opened);
    free(opened);
    const int required = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    int seals = fcntl(fd, F_GET_SEALS);
    CHECK(seals >= 0 && (seals & required) == required);
    struct tunix_render_provider info;
    CHECK(pread(fd, &info, sizeof(info), 0) == sizeof(info));
    CHECK(!close(fd) && info.version == TU_RENDER_PROVIDER_VERSION && info.size == sizeof(info));
    CHECK(info.imports && info.exports && info.provider && info.protocol && !info.context);
    return info;
}

static struct tunix_render_single describe(int fd) {
    struct tunix_render_single view = {
        .image = {.version = TU_RENDER_IMAGE_VERSION, .size = sizeof(view)}};
    CHECK(!ioctl(fd, TU_RENDER_DESCRIBE_IMAGE, &view) && tunix_render_snapshot_layout(&view));
    CHECK(view.image.width == Width && view.image.height == Height);
    return view;
}

static xcb_pixmap_t send_image(int fd, struct tunix_render_single view, int reject) {
    xcb_pixmap_t pixmap = xcb_generate_id(conn);
    checked(xcb_dri3_pixmap_from_buffers_checked(
                conn, pixmap, window, 1, Width, Height, view.plane.stride, view.plane.offset, 0, 0,
                0, 0, 0, 0, screen->root_depth, 32, view.image.modifier, &fd),
            reject);
    return pixmap;
}

static uint64_t export_id(xcb_pixmap_t pixmap) {
    xcb_dri3_buffers_from_pixmap_reply_t* buffers =
        xcb_dri3_buffers_from_pixmap_reply(conn, xcb_dri3_buffers_from_pixmap(conn, pixmap), NULL);
    CHECK(buffers && buffers->nfd == 1);
    int fd = *xcb_dri3_buffers_from_pixmap_reply_fds(conn, buffers);
    struct tunix_render_single actual = describe(fd);
    CHECK(actual.image.modifier == buffers->modifier);
    CHECK(*xcb_dri3_buffers_from_pixmap_strides(buffers) == actual.plane.stride);
    CHECK(*xcb_dri3_buffers_from_pixmap_offsets(buffers) == actual.plane.offset);
    close(fd);
    free(buffers);
    return actual.image.allocation;
}

static void pixel(xcb_pixmap_t pixmap, int x, uint32_t expected) {
    xcb_get_image_reply_t* image = xcb_get_image_reply(
        conn, xcb_get_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, x, 7, 1, 1, UINT32_MAX), NULL);
    CHECK(image && xcb_get_image_data_length(image) == 4);
    uint32_t value;
    memcpy(&value, xcb_get_image_data(image), sizeof(value));
    if ((value & 0xffffffu) != expected)
        fprintf(stderr, "pixel %x expected %x\n", value, expected);
    CHECK((value & 0xffffffu) == expected);
    free(image);
}

static void present(xcb_pixmap_t pixmap) {
    xcb_present_event_t id = xcb_generate_id(conn);
    xcb_special_event_t* events = xcb_register_for_special_xge(conn, &xcb_present_id, id, NULL);
    CHECK(events);
    checked(xcb_present_select_input_checked(conn, id, window,
                                             XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY |
                                                 XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY),
            0);
    checked(xcb_present_pixmap_checked(conn, window, pixmap, 37, XCB_NONE, XCB_NONE, 0, 0, XCB_NONE,
                                       XCB_NONE, XCB_NONE, 0, 0, 0, 0, 0, NULL),
            0);
    xcb_present_complete_notify_event_t* event;
    do {
        event = (void*)xcb_wait_for_special_event(conn, events);
        CHECK(event);
        if (event->event_type == XCB_PRESENT_COMPLETE_NOTIFY)
            break;
        free(event);
    } while (1);
    fprintf(stderr, "Present mode=%u msc=%lu\n", event->mode, (unsigned long)event->msc);
    CHECK(event->serial == 37 && event->mode == XCB_PRESENT_COMPLETE_MODE_FLIP);
    free(event);
    checked(xcb_present_select_input_checked(conn, id, window, 0), 0);
    xcb_unregister_for_special_event(conn, events);
}

static void fences(void) {
    int fd = xshmfence_alloc_shm();
    CHECK(fd >= 0);
    struct xshmfence* mapping = xshmfence_map_shm(fd);
    CHECK(mapping && !xshmfence_query(mapping));
    xcb_sync_fence_t fence = xcb_generate_id(conn);
    checked(xcb_dri3_fence_from_fd_checked(conn, window, fence, 0, fd), 0);
    // Wait in a different process from both the X connection owner and
    // Xwayland. A private rather than object-relative futex cannot wake it.
    pid_t waiter = fork();
    CHECK(waiter >= 0);
    if (!waiter) {
        alarm(3);
        _exit(xshmfence_await(mapping) != 0);
    }
    usleep(20000);
    checked(xcb_sync_trigger_fence_checked(conn, fence), 0);
    int status;
    CHECK(waitpid(waiter, &status, 0) == waiter && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(xshmfence_query(mapping));
    checked(xcb_sync_reset_fence_checked(conn, fence), 0);
    CHECK(!xshmfence_query(mapping));
    checked(xcb_sync_destroy_fence_checked(conn, fence), 0);
    xshmfence_unmap_shm(mapping);
    checked(xcb_dri3_fence_from_fd_checked(conn, window, xcb_generate_id(conn), 0,
                                           memfd_create("short", MFD_CLOEXEC)),
            1);
}

int main(void) {
    setbuf(stdout, NULL);
    conn = xcb_connect(NULL, NULL);
    CHECK(conn && !xcb_connection_has_error(conn));
    screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
    struct tunix_render_provider peer = discover();
    printf("X11 DRI3 provider=%lu\n", (unsigned long)peer.provider);
    window = xcb_generate_id(conn);
    checked(xcb_create_window_checked(conn, screen->root_depth, window, screen->root, 0, 0, Width,
                                      Height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                                      XCB_CW_EVENT_MASK, (uint32_t[]){XCB_EVENT_MASK_EXPOSURE}),
            0);
    checked(xcb_map_window_checked(conn, window), 0);
    for (;;) {
        xcb_generic_event_t* event = xcb_wait_for_event(conn);
        CHECK(event);
        int exposed = (event->response_type & 0x7f) == XCB_EXPOSE;
        free(event);
        if (exposed)
            break;
    }
    fences();
    puts("Shared X Sync fence passed");

    uint64_t saved = tunix_render_select(peer.provider);
    EGLDisplay dpy =
        eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    CHECK(dpy && eglInitialize(dpy, NULL, NULL));
    tunix_render_select(saved);
    EGLContext context = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT,
                                          (EGLint[]){EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE});
    CHECK(context && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    uint8_t* data = malloc(Width * Height * 4);
    CHECK(data);
    for (int i = 0; i < Width * Height; i++)
        memcpy(&data[i * 4], "\x29\x4a\xde\xff", 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, Width, Height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
    free(data);
    glFlush();
    EGLImage image =
        eglCreateImage(dpy, context, EGL_GL_TEXTURE_2D, (void*)(uintptr_t)texture, NULL);
    CHECK(image);
    int fd = eglExportTunixImageForLayoutsTUNIX(dpy, image, peer.imports);
    CHECK(fd >= 0 && eglDestroyImage(dpy, image));
    glDeleteTextures(1, &texture);
    struct tunix_render_single view = describe(fd), bad = view;
    bad.plane.stride++;
    send_image(dup(fd), bad, 1);
    bad = view;
    bad.image.modifier ^= 1;
    send_image(dup(fd), bad, 1);
    send_image(memfd_create("not-image", MFD_CLOEXEC), view, 1);
    // The single-buffer request has neither an offset nor a modifier field.
    // Use it only when the full allocation fits, including any padding.
    if (!view.plane.offset && view.plane.stride <= UINT16_MAX && view.image.bytes <= UINT32_MAX) {
        xcb_pixmap_t legacy = xcb_generate_id(conn);
        for (int wrong = 1; wrong >= 0; --wrong) {
            int copy = dup(fd);
            CHECK(copy >= 0);
            checked(xcb_dri3_pixmap_from_buffer_checked(
                        conn, legacy, window, view.image.bytes - wrong, Width, Height,
                        view.plane.stride, screen->root_depth, 32, copy),
                    wrong);
        }
        xcb_dri3_buffer_from_pixmap_reply_t* reply = xcb_dri3_buffer_from_pixmap_reply(
            conn, xcb_dri3_buffer_from_pixmap(conn, legacy), NULL);
        CHECK(reply && reply->nfd == 1 && reply->size == view.image.bytes &&
              reply->stride == view.plane.stride);
        int copy = *xcb_dri3_buffer_from_pixmap_reply_fds(conn, reply);
        CHECK(describe(copy).image.allocation == view.image.allocation);
        close(copy);
        free(reply);
        checked(xcb_free_pixmap_checked(conn, legacy), 0);
    }
    xcb_pixmap_t p = send_image(dup(fd), view, 0);
    CHECK(export_id(p) == view.image.allocation);
    pixel(p, 4, Color);
    xcb_gcontext_t gc = xcb_generate_id(conn);
    checked(xcb_create_gc_checked(conn, gc, p, XCB_GC_FOREGROUND, (uint32_t[]){0x993440}), 0);
    checked(xcb_poly_fill_rectangle_checked(conn, p, gc, 1, (xcb_rectangle_t[]){{0, 0, 12, 12}}),
            0);
    pixel(p, 4, 0x993440);
    pixel(p, 21, Color);
    CHECK(export_id(p) != view.image.allocation);
    checked(xcb_free_pixmap_checked(conn, p), 0);
    p = send_image(dup(fd), view, 0);
    pixel(p, 4, Color);
    checked(xcb_free_pixmap_checked(conn, p), 0);
    puts("Image validation and writable pixmap isolation passed");

    p = send_image(fd, view, 0);
    present(p);
    checked(xcb_free_pixmap_checked(conn, p), 0);
    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(dpy, context) && eglTerminate(dpy));
    // Leave the frame visible to the desktop pixel oracle after the producer exits EGL.
    usleep(950000);
    xcb_disconnect(conn);
    puts("Direct DRI3 Present passed");
    return 0;
}
