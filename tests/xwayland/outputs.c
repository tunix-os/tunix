// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// The session's supervised panel drives TVVT's public shell protocol. Keep
// this private Wayland connection out of the X client exercising RandR.
#include "checks.h"
#include "shell.h"
#include <X11/extensions/Xrandr.h>
#include <X11/Xatom.h>

struct Panel {
    struct tvvt_shell_v1* shell;
    struct wl_output* primary;
    struct wl_output* second;
    int result;
};

static void global(void* data, struct wl_registry* registry, uint32_t id, const char* interface,
                   uint32_t version) {
    (void)version;
    struct Panel* p = data;
    if (!strcmp(interface, "tvvt_shell_v1"))
        p->shell = wl_registry_bind(registry, id, &tvvt_shell_v1_interface, 1);
    if (!strcmp(interface, "wl_output")) {
        struct wl_output* output = wl_registry_bind(registry, id, &wl_output_interface, 1);
        if (!p->primary)
            p->primary = output;
        else
            p->second = output;
    }
}

static void remove_global(void* data, struct wl_registry* registry, uint32_t id) {
    (void)data;
    (void)registry;
    (void)id;
}

static void result(void* data, struct tvvt_shell_v1* shell, int32_t error) {
    (void)shell;
    ((struct Panel*)data)->result = error;
}

static void changed(void* data, struct tvvt_shell_v1* shell) {
    (void)data;
    (void)shell;
}

int serve_panel(int fd) {
    struct wl_display* display = wl_display_connect(NULL);
    CHECK(display);
    struct Panel p = {0};
    struct wl_registry* registry = wl_display_get_registry(display);
    static const struct wl_registry_listener events = {global, remove_global};
    static const struct tvvt_shell_v1_listener controls = {.result = result, .changed = changed};
    CHECK(!wl_registry_add_listener(registry, &events, &p));
    CHECK(wl_display_roundtrip(display) >= 0 && p.shell && p.primary && !p.second);
    CHECK(!tvvt_shell_v1_add_listener(p.shell, &controls, &p));
    struct pollfd wait[] = {{fd, POLLIN, 0}, {wl_display_get_fd(display), POLLIN, 0}};
    while (poll(wait, 2, -1) > 0 && !((wait[0].revents | wait[1].revents) & (POLLHUP | POLLERR))) {
        if ((wait[1].revents & POLLIN) && wl_display_dispatch(display) < 0)
            break;
        if (!(wait[0].revents & POLLIN))
            continue;
        char cmd;
        if (recv(fd, &cmd, 1, 0) != 1)
            break;
        p.result = -1;
        switch (cmd) {
        case '+':
            tvvt_shell_v1_attach(p.shell, "", 700, 520, 24000);
            break;
        case '>':
            tvvt_shell_v1_action(p.shell, "move-monitor", "right");
            break;
        case 's':
            tvvt_shell_v1_action(p.shell, "scale", "125");
            break;
        case 'r':
            tvvt_shell_v1_action(p.shell, "rotate", "90");
            break;
        case '-':
            CHECK(p.second);
            tvvt_shell_v1_detach(p.shell, p.second);
            break;
        default:
            CHECK(false);
        }
        CHECK(wl_display_roundtrip(display) >= 0 && p.result == 0);
        CHECK(send(fd, &cmd, 1, MSG_NOSIGNAL) == 1);
    }
    wl_display_disconnect(display);
    return 0;
}

static void command(int channel, char cmd) {
    struct pollfd pfd = {channel, POLLIN, 0};
    char reply;
    CHECK(send(channel, &cmd, 1, MSG_NOSIGNAL) == 1 && poll(&pfd, 1, 3000) == 1 &&
          recv(channel, &reply, 1, 0) == 1 && reply == cmd);
}

static bool workarea_matches(Display* d, int width, int height) {
    Atom type;
    int format;
    unsigned long count, remaining;
    unsigned char* data = NULL;
    CHECK(XGetWindowProperty(d, DefaultRootWindow(d), XInternAtom(d, "_NET_WORKAREA", False), 0, 4,
                             False, XA_CARDINAL, &type, &format, &count, &remaining,
                             &data) == Success);
    long* box = (long*)data;
    bool ok = type == XA_CARDINAL && format == 32 && count == 4 && !remaining && !box[0] &&
              !box[1] && box[2] == width && box[3] == height;
    XFree(data);
    return ok;
}

static void expect_outputs(Display* d, int width, int height) {
    // With TVVT scaling, XRandR and the work area must end at the same
    // reachable logical edge. Reserving physical extents for emulated modes
    // here would leave an invisible strip beyond the scaled side output.
    const int root_w = 960 + width, root_h = height > 600 ? height : 600;
    Window root = DefaultRootWindow(d);
    int x = 0, y = 0, n = 0;
    unsigned w = 0, h = 0;
    XWindowAttributes a;
    for (int i = 0; i < 100; ++i) {
        CHECK(XGetWindowAttributes(d, root, &a));
        XRRScreenResources* rr = XRRGetScreenResourcesCurrent(d, root);
        CHECK(rr);
        RROutput primary = XRRGetOutputPrimary(d, root);
        bool found_primary = false;
        n = 0;
        for (int j = 0; j < rr->ncrtc; ++j) {
            XRRCrtcInfo* crtc = XRRGetCrtcInfo(d, rr, rr->crtcs[j]);
            if (!crtc)
                continue;
            if (crtc->mode) {
                ++n;
                if (crtc->x) {
                    x = crtc->x;
                    y = crtc->y;
                    w = crtc->width;
                    h = crtc->height;
                } else if (crtc->noutput && crtc->outputs[0] == primary && !crtc->y &&
                           crtc->width == 960 && crtc->height == 600)
                    found_primary = true;
            }
            XRRFreeCrtcInfo(crtc);
        }
        XRRFreeScreenResources(rr);
        if (a.width == root_w && a.height == root_h && workarea_matches(d, root_w, root_h) &&
            found_primary && n == (width ? 2 : 1) &&
            (!width || (x == 960 && y == 0 && w == (unsigned)width && h == (unsigned)height)))
            return;
        pause_tick();
    }
    fprintf(stderr, "RandR root %dx%d monitors %d side %ux%u+%d+%d expected %dx%d\n", a.width,
            a.height, n, w, h, x, y, width, height);
    CHECK(false);
}

static void expect_side(Display* d, Window w, bool side) {
    XWindowAttributes a;
    for (int i = 0; i < 100; ++i) {
        CHECK(XGetWindowAttributes(d, w, &a));
        if (a.x >= 0 && (a.x >= 960) == side)
            return;
        pause_tick();
    }
    fprintf(stderr, "Expected window on %s, at %d,%d\n", side ? "side" : "primary", a.x, a.y);
    CHECK(false);
}

void test_outputs(int channel) {
    Display* d = XOpenDisplay(NULL);
    CHECK(d);
    int major, minor;
    CHECK(XRRQueryVersion(d, &major, &minor));
    expect_outputs(d, 0, 0);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 230, 150, 0, 0, 0x29d7dc);
    XMapWindow(d, w);
    expect_focus(d, w);
    command(channel, '+');
    expect_outputs(d, 700, 520);
    command(channel, '>');
    expect_side(d, w, true);
    command(channel, 's');
    expect_outputs(d, 560, 416);
    command(channel, 'r');
    expect_outputs(d, 416, 560);
    command(channel, '-');
    expect_outputs(d, 0, 0);
    expect_side(d, w, false);
    XDestroyWindow(d, w);
    XCloseDisplay(d);
    printf("Xwayland RandR %d.%d migration, scale, rotation and unplug passed\n", major, minor);
}
