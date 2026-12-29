// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// This probe also builds on other X11 systems. Unmapped InputOutput windows
// measure resource creation without moving focus or consulting the WM.
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/xcb.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts))
        exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int compare(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static void sync_root(xcb_connection_t* conn, xcb_window_t root) {
    xcb_get_geometry_reply_t* r = xcb_get_geometry_reply(conn, xcb_get_geometry(conn, root), NULL);
    if (!r || xcb_connection_has_error(conn))
        exit(1);
    free(r);
}

// Mirror tests/wayland/latency.c. Each key selects the next pre-painted
// surface. The same external observer checks the color before sending the
// next key, including one full color cycle of unmeasured warmup.
static int key_updates(xcb_connection_t* conn, xcb_screen_t* screen, const char* count) {
    enum { width = 96, height = 64, colors = 64 };

    char* end;
    unsigned long n = strtoul(count, &end, 10);
    if (!n || *end || n > UINT32_MAX - colors - 1)
        return 1;

    xcb_window_t win = xcb_generate_id(conn);
    uint32_t events = XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS;
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, screen->root, 0, 0, width, height, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, XCB_CW_EVENT_MASK,
                      &events);
    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, win, XCB_GC_GRAPHICS_EXPOSURES, (uint32_t[]){0});
    xcb_rectangle_t box = {0, 0, width, height};
    xcb_pixmap_t tiles[colors];
    for (unsigned i = 0; i < colors; ++i) {
        tiles[i] = xcb_generate_id(conn);
        xcb_create_pixmap(conn, screen->root_depth, tiles[i], win, width, height);
        uint32_t pixel = 0x402080 + (i << 16);
        xcb_change_gc(conn, gc, XCB_GC_FOREGROUND, &pixel);
        xcb_poly_fill_rectangle(conn, tiles[i], gc, 1, &box);
    }
    xcb_map_window(conn, win);
    if (xcb_flush(conn) <= 0)
        return 1;
    unsigned sequence = 0;
    for (;;) {
        xcb_generic_event_t* event = xcb_wait_for_event(conn);
        if (!event)
            return 1;
        int type = event->response_type & 0x7f;
        free(event);
        if (!type)
            return 1;
        if (type == XCB_KEY_PRESS) {
            if (++sequence > colors + n)
                break; // The observer saw the final frame and retired us.
        } else if (type != XCB_EXPOSE) {
            continue;
        }
        xcb_copy_area(conn, tiles[sequence % colors], win, gc, 0, 0, 0, 0, width, height);
        if (xcb_flush(conn) <= 0)
            return 1;
    }
    return 0; // Closing the connection releases all pixmaps together.
}

int main(int argc, char** argv) {
    int screen;
    xcb_connection_t* conn = xcb_connect(NULL, &screen);
    if (!conn || xcb_connection_has_error(conn))
        return 1;
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn));
    for (int i = 0; i < screen && it.rem; ++i)
        xcb_screen_next(&it);
    if (!it.rem)
        return 1;
    if (argc != 1) {
        int status =
            argc == 3 && !strcmp(argv[1], "--keys") ? key_updates(conn, it.data, argv[2]) : 1;
        xcb_disconnect(conn);
        return status;
    }
    xcb_window_t root = it.data->root;

    enum { samples = 2048 };

    uint64_t times[samples];
    sync_root(conn, root);
    for (int i = 0; i < samples; ++i) {
        uint64_t before = now_ns();
        sync_root(conn, root);
        times[i] = now_ns() - before;
    }
    qsort(times, samples, sizeof(times[0]), compare);
    printf("XCB GetGeometry n=%d p50=%" PRIu64 " p95=%" PRIu64 " p99=%" PRIu64 " ns\n", samples,
           times[samples / 2], times[95 * samples / 100], times[99 * samples / 100]);

    // Keep the window manager out of this timer. Even unmapped toplevels
    // produce root SubstructureNotify traffic and can disappear while the
    // WM is still selecting events on them.
    xcb_window_t parent = xcb_generate_id(conn);
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, parent, root, 0, 0, 128, 128, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, it.data->root_visual, 0, NULL);
    sync_root(conn, root);
    uint64_t before = now_ns();
    for (int i = 0; i < samples; ++i) {
        xcb_window_t win = xcb_generate_id(conn);
        xcb_create_window(conn, XCB_COPY_FROM_PARENT, win, parent, 0, 0, 128, 128, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, it.data->root_visual, 0, NULL);
        xcb_destroy_window(conn, win);
    }
    sync_root(conn, root);
    uint64_t elapsed = now_ns() - before;
    xcb_destroy_window(conn, parent);
    xcb_generic_event_t* event;
    while ((event = xcb_poll_for_event(conn))) {
        int type = event->response_type;
        free(event);
        if (!type)
            return 1;
    }
    printf("XCB create+destroy n=%d mean=%" PRIu64 " ns\n", samples, elapsed / samples);
    xcb_disconnect(conn);
    return 0;
}
