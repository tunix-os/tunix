// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "checks.h"
#include <X11/Xatom.h>
#include <X11/Xutil.h>

static void message(Display* d, Window w, const char* name, long a, Atom b, Atom c) {
    XEvent event = {.xclient = {.type = ClientMessage,
                                .window = w,
                                .message_type = XInternAtom(d, name, False),
                                .format = 32,
                                .data = {.l = {a, (long)b, (long)c, 1, 0}}}};
    CHECK(XSendEvent(d, DefaultRootWindow(d), False,
                     SubstructureNotifyMask | SubstructureRedirectMask, &event));
    XFlush(d);
}

void expect_focus(Display* d, Window w) {
    Window focus;
    int revert;
    for (int i = 0; i < 100; ++i) {
        XGetInputFocus(d, &focus, &revert);
        if (focus == w)
            return;
        pause_tick();
    }
    fprintf(stderr, "Expected focus on 0x%lx, got 0x%lx\n", w, focus);
    CHECK(false);
}

void expect_box(Display* d, Window w, int x, int y, int width, int height) {
    XWindowAttributes a;
    for (int i = 0; i < 100; ++i) {
        CHECK(XGetWindowAttributes(d, w, &a));
        if (a.x == x && a.y == y && a.width == width && a.height == height)
            return;
        pause_tick();
    }
    fprintf(stderr, "Expected %dx%d+%d+%d, got %dx%d+%d+%d\n", width, height, x, y, a.width,
            a.height, a.x, a.y);
    CHECK(false);
}

static bool property_contains(Display* d, Window w, const char* prop, Atom type,
                              unsigned long value) {
    Atom actual;
    unsigned long items, remaining;
    unsigned char* data;
    int format;
    CHECK(XGetWindowProperty(d, w, XInternAtom(d, prop, False), 0, 1024, False, type, &actual,
                             &format, &items, &remaining, &data) == Success);
    bool found = false;
    if (actual == type && format == 32)
        for (unsigned long i = 0; i < items; ++i)
            found |= ((unsigned long*)data)[i] == value;
    XFree(data);
    return found;
}

static void expect_state(Display* d, Window w, Atom state, bool enabled) {
    for (int i = 0; i < 100; ++i) {
        if (property_contains(d, w, "_NET_WM_STATE", XA_ATOM, state) == enabled)
            return;
        pause_tick();
    }
    fprintf(stderr, "Expected %s = %d\n", XGetAtomName(d, state), enabled);
    CHECK(false);
}

void test_windows(void) {
    Display* d = XOpenDisplay(NULL);
    CHECK(d);
    Window root = DefaultRootWindow(d);
    Window w = XCreateSimpleWindow(d, root, 7, 8, 400, 288, 0, 0, 0x148539);
    Atom close = XInternAtom(d, "WM_DELETE_WINDOW", False);
    Atom full = XInternAtom(d, "_NET_WM_STATE_FULLSCREEN", False);
    Atom vert = XInternAtom(d, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    Atom horz = XInternAtom(d, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    XSizeHints hints = {.flags = PMinSize | PResizeInc,
                        .min_width = 80,
                        .min_height = 48,
                        .width_inc = 8,
                        .height_inc = 16};
    XSetWMNormalHints(d, w, &hints);
    XSetWMProtocols(d, w, &close, 1);
    XClassHint name = {"fixture", "Fixture"};
    XSetClassHint(d, w, &name);
    XStoreName(d, w, "Fixture");
    XMapWindow(d, w);
    expect_focus(d, w);
    expect_pixels(0x148539);
    CHECK(property_contains(d, root, "_NET_CLIENT_LIST", XA_WINDOW, w));
    XMoveResizeWindow(d, w, 110, 100, 363, 225);
    expect_box(d, w, 110, 100, 360, 224);
    message(d, w, "_NET_WM_STATE", 1, vert, horz);
    expect_state(d, w, vert, true);
    expect_state(d, w, horz, true);
    message(d, w, "_NET_WM_STATE", 0, vert, horz);
    expect_state(d, w, vert, false);
    message(d, w, "_NET_WM_STATE", 1, full, None);
    expect_state(d, w, full, true);
    XWindowAttributes screen;
    CHECK(XGetWindowAttributes(d, root, &screen));
    expect_box(d, w, 0, 0, screen.width, screen.height);
    message(d, w, "_NET_WM_STATE", 0, full, None);
    expect_box(d, w, 110, 100, 360, 224);

    // A menu gets no task and no keyboard activation. A transient modal
    // dialog does, and redirects focus requests for its parent.
    XSetWindowAttributes attr = {.override_redirect = True, .background_pixel = 0xed1753};
    Window popup = XCreateWindow(d, root, 130, 128, 176, 100, 0, CopyFromParent, InputOutput,
                                 CopyFromParent, CWOverrideRedirect | CWBackPixel, &attr);
    XSetTransientForHint(d, popup, w);
    XMapRaised(d, popup);
    XSync(d, False);
    expect_pixels(0xed1753);
    expect_focus(d, w);
    CHECK(!property_contains(d, root, "_NET_CLIENT_LIST", XA_WINDOW, popup));
    XDestroyWindow(d, popup);

    // A managed utility can independently decline keyboard focus via ICCCM.
    Window tool = XCreateSimpleWindow(d, root, 0, 0, 240, 140, 0, 0, 0xfcb152);
    XWMHints no_input = {.flags = InputHint, .input = False};
    XSetWMHints(d, tool, &no_input);
    XMapWindow(d, tool);
    XSync(d, False);
    expect_pixels(0xfcb152);
    expect_focus(d, w);
    XDestroyWindow(d, tool);

    // Send initial hints before the WM can subscribe to property changes.
    XGrabServer(d);
    Window dialog = XCreateSimpleWindow(d, root, 0, 0, 184, 118, 0, 0, 0x2135d3);
    Atom modal = XInternAtom(d, "_NET_WM_STATE_MODAL", False);
    XChangeProperty(d, dialog, XInternAtom(d, "_NET_WM_STATE", False), XA_ATOM, 32, PropModeReplace,
                    (unsigned char*)&modal, 1);
    XSetTransientForHint(d, dialog, w);
    XMapWindow(d, dialog);
    XUngrabServer(d);
    expect_focus(d, dialog);
    message(d, w, "_NET_ACTIVE_WINDOW", 1, None, None);
    expect_pixels(0x2135d3);
    expect_state(d, dialog, modal, true);
    expect_focus(d, dialog);
    XDestroyWindow(d, dialog);
    expect_focus(d, w);

    // A withdrawn XID may acquire a second Wayland surface before it dies.
    XUnmapWindow(d, w);
    XSync(d, False);
    for (int i = 0; i < 100 && property_contains(d, root, "_NET_CLIENT_LIST", XA_WINDOW, w); ++i)
        pause_tick();
    CHECK(!property_contains(d, root, "_NET_CLIENT_LIST", XA_WINDOW, w));
    XMapWindow(d, w);
    expect_focus(d, w);
    message(d, w, "_NET_CLOSE_WINDOW", CurrentTime, None, None);
    XEvent event;
    for (int i = 0; i < 100; ++i) {
        if (XCheckTypedWindowEvent(d, w, ClientMessage, &event) &&
            event.xclient.message_type == XInternAtom(d, "WM_PROTOCOLS", False) &&
            (Atom)event.xclient.data.l[0] == close) {
            XDestroyWindow(d, w);
            XCloseDisplay(d);
            puts("Xwayland managed geometry, states, menus, modal, remap and close passed");
            return;
        }
        pause_tick();
    }
    CHECK(!"missing WM_DELETE_WINDOW");
}
