// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// One local X display per graphical login. wlroots owns the listening sockets
// for the life of the compositor. Xwayland runs only while clients need it.
#include "desktop.h"
#include <X11/Xauth.h>
#include <sys/random.h>

static char* write_authority(const char* display) {
    char host[HOST_NAME_MAX + 1], cookie[16];
    char* path = NULL;
    if (gethostname(host, sizeof(host)) ||
        asprintf(&path, "%s/.Xauthority-XXXXXX", getenv("XDG_RUNTIME_DIR")) < 0)
        return NULL;
    int fd = mkostemp(path, O_CLOEXEC);
    if (fd < 0) {
        free(path);
        return NULL;
    }
    FILE* file = fdopen(fd, "wb");
    if (!file) {
        close(fd);
        goto failed;
    }
    char protocol[] = "MIT-MAGIC-COOKIE-1";
    Xauth record = {
        .family = FamilyLocal,
        .address_length = strlen(host),
        .address = host,
        .number_length = strlen(display + 1),
        .number = (char*)display + 1,
        .name_length = sizeof(protocol) - 1,
        .name = protocol,
        .data_length = sizeof(cookie),
        .data = cookie,
    };
    bool ok = !getentropy(cookie, sizeof(cookie)) && XauWriteAuth(file, &record);
    explicit_bzero(cookie, sizeof(cookie));
    if (!fclose(file) && ok)
        return path;
failed:
    unlink(path);
    free(path);
    return NULL;
}

void stop_xwayland(struct Desktop* desktop) {
    if (desktop->xwayland) {
        if (desktop->xwindow.notify) {
            wl_list_remove(&desktop->xwindow.link);
            wl_list_remove(&desktop->xready.link);
            wl_list_remove(&desktop->xstart.link);
        }
        if (desktop->xstop.notify)
            wl_list_remove(&desktop->xstop.link);
        wlr_xwayland_destroy(desktop->xwayland);
        desktop->xwayland = NULL;
    }
    if (desktop->xauthority) {
        unlink(desktop->xauthority);
        free(desktop->xauthority);
        desktop->xauthority = NULL;
    }
}

// EWMH describes a single virtual root. Report the bounding rectangle of
// active usable outputs. Per-monitor placement always uses TVVT's exact boxes.
void xwayland_workarea(struct Desktop* desktop) {
    if (!desktop->xwayland || !desktop->xwayland->xwm)
        return;
    struct wlr_box box = {0};
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->wlr || !output->root || wlr_box_empty(&output->usable))
            continue;
        struct wlr_box area = output->usable;
        area.x += output->root->node.x;
        area.y += output->root->node.y;
        if (wlr_box_empty(&box))
            box = area;
        else {
            int right = box.x + box.width, bottom = box.y + box.height;
            if (area.x < box.x)
                box.x = area.x;
            if (area.y < box.y)
                box.y = area.y;
            box.width = (area.x + area.width > right ? area.x + area.width : right) - box.x;
            box.height = (area.y + area.height > bottom ? area.y + area.height : bottom) - box.y;
        }
    }
    if (!wlr_box_empty(&box) && !wlr_box_equal(&box, &desktop->xwork)) {
        desktop->xwork = box;
        uint32_t scale = desktop->x11_scale120;
        int64_t right = x11_pixels((int64_t)box.x + box.width, scale);
        int64_t bottom = x11_pixels((int64_t)box.y + box.height, scale);
        box.x = clamp_axis(x11_pixels(box.x, scale), 0, INT_MAX);
        box.y = clamp_axis(x11_pixels(box.y, scale), 0, INT_MAX);
        box.width = clamp_axis(right - box.x, 1, INT_MAX);
        box.height = clamp_axis(bottom - box.y, 1, INT_MAX);
        wlr_xwayland_set_workareas(desktop->xwayland, &box, 1);
        xcb_flush(wlr_xwayland_get_xwm_connection(desktop->xwayland));
    }
}

static void xstop(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, xstop);
    wl_list_remove(&listener->link);
    listener->notify = NULL;
    desktop->x11_scale120 = 0;
    monitors_reference_changed(desktop);
}

// wlroots signals immediately before forking the lazy X server. Keep its
// root coordinates, viewport and DPI fixed until that server exits. A desktop
// preview or a monitor change must never disconnect running X applications.
static void xstart(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, xstart);
    struct wl_client* client = desktop->xwayland->server->client;
    desktop->xstop.notify = xstop;
    wl_client_add_destroy_listener(client, &desktop->xstop);
    uint32_t scale = desktop->x11_preference;
    if (scale < 120)
        scale = 120;
    desktop->x11_scale120 = scale;
    monitors_reference_changed(desktop);
    wlr_log(WLR_INFO, "Xwayland root scale %u/120", scale);
}

// Supply application-facing X resources without changing the environment or
// scaling behavior of Qt, GTK or SDL in their native Wayland processes.
static void publish_xdpi(struct Desktop* desktop) {
    uint32_t scale = desktop->x11_scale120;
    if (scale == 120)
        return;
    xcb_connection_t* xcb = wlr_xwayland_get_xwm_connection(desktop->xwayland);
    xcb_screen_iterator_t screen = xcb_setup_roots_iterator(xcb_get_setup(xcb));
    if (!screen.rem)
        return;
    char resources[128];
    int count = snprintf(resources, sizeof(resources), "Xft.dpi:\t%d\nXcursor.size:\t%d\n",
                         (int)x11_pixels(96, scale),
                         clamp_axis(x11_pixels(desktop->input.theme->size, scale), 1, INT_MAX));
    if (count > 0 && (size_t)count < sizeof(resources))
        xcb_change_property(xcb, XCB_PROP_MODE_APPEND, screen.data->root, XCB_ATOM_RESOURCE_MANAGER,
                            XCB_ATOM_STRING, 8, count, resources);
    xcb_flush(xcb);
}

static void xready(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, xready);
    publish_xdpi(desktop);
    desktop->xwork = (struct wlr_box){0};
    xwayland_workarea(desktop);
}

bool start_xwayland(struct Desktop* desktop, struct wlr_compositor* compositor) {
    // Keep the listener, cookie and display number stable across lazy starts
    // and crashes. Dispatch cannot enter the listener before this returns.
    struct wlr_xwayland* x = wlr_xwayland_create(desktop->display, compositor, true);
    if (!x)
        return false;
    desktop->xwayland = x;
    desktop->xauthority = write_authority(x->display_name);
    if (!desktop->xauthority || setenv("XAUTHORITY", desktop->xauthority, 1) ||
        setenv("DISPLAY", x->display_name, 1)) {
        unsetenv("XAUTHORITY");
        stop_xwayland(desktop);
        return false;
    }
    x->server->options.auth_file = desktop->xauthority;
    subscribe(&x->events.new_surface, &desktop->xwindow, new_xwindow);
    subscribe(&x->server->events.start, &desktop->xstart, xstart);
    subscribe(&x->events.ready, &desktop->xready, xready);
    wlr_xwayland_set_seat(x, desktop->input.seat);
    publish_x11_environment(desktop);
    return true;
}
