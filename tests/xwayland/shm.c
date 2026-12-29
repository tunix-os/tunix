// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "checks.h"
#include <sys/mman.h>
#include <sys/shm.h>
#include <xcb/shm.h>

// Use the same pixels, drawable and batch fences on both paths. This measures
// server completion, not a display refresh or scanout latency.
enum { Width = 256, Height = 192, Bytes = Width * Height * 4, Frames = 96 };

static void checked(xcb_connection_t* conn, xcb_void_cookie_t cookie, int line) {
    xcb_generic_error_t* error = xcb_request_check(conn, cookie);
    if (error)
        fprintf(stderr, "X11 error %d on request %u.%u at shm.c:%d\n", error->error_code,
                error->major_code, error->minor_code, line);
    CHECK(!error && !xcb_connection_has_error(conn));
}

#define CHECK_X(request) checked(conn, (request), __LINE__)

static uint64_t now(void) {
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static struct tunix_unix_stream_info stream_info(xcb_connection_t* conn) {
    struct tunix_unix_stream_info info;
    socklen_t size = sizeof(info);
    CHECK(
        !getsockopt(xcb_get_file_descriptor(conn), SOL_SOCKET, SO_TUNIX_STREAM_INFO, &info, &size));
    CHECK(size == sizeof(info));
    return info;
}

static void barrier(xcb_connection_t* conn) {
    xcb_get_input_focus_reply_t* reply =
        xcb_get_input_focus_reply(conn, xcb_get_input_focus(conn), NULL);
    CHECK(reply);
    free(reply);
}

static void measure(xcb_connection_t* conn, xcb_drawable_t target, xcb_gcontext_t gc,
                    const uint32_t* pixels, xcb_shm_seg_t seg, uint8_t depth) {
    barrier(conn);
    struct tunix_unix_stream_info before = stream_info(conn);
    uint64_t start = now();
    for (int i = 0; i < Frames; ++i) {
        if (seg)
            xcb_shm_put_image(conn, target, gc, Width, Height, 0, 0, Width, Height, 0, 0, depth,
                              XCB_IMAGE_FORMAT_Z_PIXMAP, false, seg, 0);
        else
            xcb_put_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, target, gc, Width, Height, 0, 0, 0,
                          depth, Bytes, (const uint8_t*)pixels);
    }
    barrier(conn);
    uint64_t elapsed = now() - start;
    struct tunix_unix_stream_info after = stream_info(conn);
    xcb_generic_event_t* event;
    while ((event = xcb_poll_for_event(conn))) {
        CHECK(event->response_type);
        free(event);
    }
    printf("X11 %s %d x %u bytes, %llu ns/image, %llu direct socket bytes\n",
           seg ? "ShmPutImage" : "PutImage", Frames, Bytes, (unsigned long long)(elapsed / Frames),
           (unsigned long long)(after.sent - before.sent));
}

static void readback(xcb_connection_t* conn, xcb_pixmap_t pixmap, xcb_shm_seg_t seg,
                     uint32_t* data) {
    memset(data, 0, Bytes);
    xcb_shm_get_image_reply_t* got =
        xcb_shm_get_image_reply(conn,
                                xcb_shm_get_image(conn, pixmap, 0, 0, Width, Height, UINT32_MAX,
                                                  XCB_IMAGE_FORMAT_Z_PIXMAP, seg, 0),
                                NULL);
    CHECK(got && got->size == Bytes);
    free(got);
    for (unsigned i = 0; i < Width * Height; ++i)
        CHECK((data[i] & 0xffffff) == (0x7310d0 ^ i));
    CHECK_X(xcb_shm_detach_checked(conn, seg));
}

static void expect_get_error(xcb_connection_t* conn, xcb_pixmap_t pixmap, xcb_shm_seg_t seg,
                             uint32_t offset, uint8_t code) {
    xcb_generic_error_t* error = NULL;
    xcb_shm_get_image_reply_t* reply =
        xcb_shm_get_image_reply(conn,
                                xcb_shm_get_image(conn, pixmap, 0, 0, Width, Height, UINT32_MAX,
                                                  XCB_IMAGE_FORMAT_Z_PIXMAP, seg, offset),
                                &error);
    CHECK(!reply && error && error->error_code == code);
    free(error);
}

void test_shm(xcb_connection_t* conn) {
    xcb_screen_t* screen = xcb_setup_roots_iterator(xcb_get_setup(conn)).data;
    CHECK(screen && screen->root_depth == 24);
    xcb_shm_query_version_reply_t* ver =
        xcb_shm_query_version_reply(conn, xcb_shm_query_version(conn), NULL);
    CHECK(ver && ver->major_version == 1 && ver->minor_version >= 2);
    printf("MIT-SHM %u.%u, shared pixmaps %u\n", ver->major_version, ver->minor_version,
           ver->shared_pixmaps);
    free(ver);
    struct tunix_unix_stream_info info = stream_info(conn);
    printf("X11 direct Unix stream eligible=%u active=%u\n", info.eligible, info.active);
    CHECK(info.active && info.received && info.sent);

    // Client-created memory, transferred by SCM_RIGHTS. XCB owns the fd
    // after AttachFd. Detach only after the server has consumed the image.
    int fd = memfd_create("X11 image", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(fd >= 0 && !ftruncate(fd, Bytes) && !fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK));
    uint32_t* pixels = mmap(NULL, Bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    for (unsigned i = 0; i < Width * Height; ++i)
        pixels[i] = 0x7310d0 ^ i;
    xcb_shm_seg_t seg = xcb_generate_id(conn);
    CHECK_X(xcb_shm_attach_fd_checked(conn, seg, fd, true));
    xcb_pixmap_t pixmap = xcb_generate_id(conn);
    xcb_gcontext_t gc = xcb_generate_id(conn);
    CHECK_X(
        xcb_create_pixmap_checked(conn, screen->root_depth, pixmap, screen->root, Width, Height));
    CHECK_X(xcb_create_gc_checked(conn, gc, pixmap, 0, NULL));
    measure(conn, pixmap, gc, pixels, XCB_NONE, screen->root_depth);
    xcb_rectangle_t rect = {0, 0, Width, Height};
    CHECK_X(xcb_poly_fill_rectangle_checked(conn, pixmap, gc, 1, &rect));
    measure(conn, pixmap, gc, pixels, seg, screen->root_depth);
    // A read-only attachment can source an upload but cannot be a destination.
    expect_get_error(conn, pixmap, seg, 0, XCB_ACCESS);
    CHECK_X(xcb_shm_detach_checked(conn, seg));
    CHECK(!munmap(pixels, Bytes));

    // A server-created segment returns the file descriptor in the reply.
    seg = xcb_generate_id(conn);
    xcb_shm_create_segment_reply_t* reply =
        xcb_shm_create_segment_reply(conn, xcb_shm_create_segment(conn, seg, Bytes, false), NULL);
    CHECK(reply && reply->nfd == 1);
    fd = *xcb_shm_create_segment_reply_fds(conn, reply);
    free(reply);
    pixels = mmap(NULL, Bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(pixels != MAP_FAILED);
    close(fd);
    // Reject an unaligned offset and an image extending beyond the mapping.
    // Neither error should consume the segment or abort the connection.
    expect_get_error(conn, pixmap, seg, 1, XCB_VALUE);
    expect_get_error(conn, pixmap, seg, 4, XCB_ACCESS);
    readback(conn, pixmap, seg, pixels);
    CHECK(!munmap(pixels, Bytes));

    // Older Xlib clients use SysV IPC. Removing the name must leave the
    // existing attachments valid through GetImage and both detachments.
    int id = shmget(IPC_PRIVATE, Bytes, IPC_CREAT | 0600);
    CHECK(id >= 0);
    pixels = shmat(id, NULL, 0);
    CHECK(pixels != (void*)-1);
    seg = xcb_generate_id(conn);
    CHECK_X(xcb_shm_attach_checked(conn, seg, id, false));
    CHECK(!shmctl(id, IPC_RMID, NULL));
    readback(conn, pixmap, seg, pixels);
    CHECK(!shmdt(pixels));
    CHECK_X(xcb_free_gc_checked(conn, gc));
    CHECK_X(xcb_free_pixmap_checked(conn, pixmap));
    puts("Xwayland MIT-SHM bidirectional FD and SysV image round trips passed");
}
