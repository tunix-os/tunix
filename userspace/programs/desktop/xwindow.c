// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// The X resource can be configured before it has a Wayland surface, and
// can withdraw and remap with a different one. Only a managed association
// has a View. Menus and tooltips stay children of the presenting scene.
struct XWindow {
    struct Desktop* desktop;
    struct wlr_xwayland_surface* x;
    struct wlr_scene_tree* popup;
    struct wl_listener associate, dissociate, destroy, popup_destroy;
    struct wl_listener configure, geometry, size, hints, decorations, parent, skip, activate, close;
};

static int increment(int size, int base, int step, int min) {
    if (base < 0 || base >= size || step < 2)
        return size;
    int adjusted = size - (size - base) % step;
    return adjusted < min ? size : adjusted;
}

void configure_xwindow(struct View* view, int width, int height, bool force) {
    const struct wlr_scene_node* root = &view_output(view)->root->node;
    const struct wlr_scene_node* content = &view->content->node;
    // Only the X11 wire representation has these limits. The native layout
    // and other clients keep their full logical coordinates.
    uint32_t scale = view->desktop->x11_scale120;
    int x = clamp_axis(x11_pixels((int64_t)root->x + view->box.x + content->x, scale), INT16_MIN,
                       INT16_MAX);
    int y = clamp_axis(x11_pixels((int64_t)root->y + view->box.y + content->y, scale), INT16_MIN,
                       INT16_MAX);
    struct wlr_xwayland_surface* window = view->x11;
    // ICCCM resize increments always refer to the application's pixel grid.
    width = clamp_axis(x11_extent(width, window->width, scale), 1, UINT16_MAX);
    height = clamp_axis(x11_extent(height, window->height, scale), 1, UINT16_MAX);
    const xcb_size_hints_t* hints = window->size_hints;
    if (!is_fullscreen(view) && hints && (hints->flags & XCB_ICCCM_SIZE_HINT_P_RESIZE_INC)) {
        const bool base = hints->flags & XCB_ICCCM_SIZE_HINT_BASE_SIZE;
        const bool min = hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE;
        int min_w = min ? hints->min_width : 0, min_h = min ? hints->min_height : 0;
        width = increment(width, base ? hints->base_width : min_w, hints->width_inc, min_w);
        height = increment(height, base ? hints->base_height : min_h, hints->height_inc, min_h);
    }
    if (force || x != window->x || y != window->y || width != window->width ||
        height != window->height)
        wlr_xwayland_surface_configure(window, x, y, width, height);
}

static void request_configure(struct wl_listener* listener, void* data) {
    struct XWindow* window = wl_container_of(listener, window, configure);
    struct wlr_xwayland_surface_configure_event* request = data;
    struct wlr_xwayland_surface* x = window->x;
    struct View* view = x->data;
    if (!view || !view->surface->mapped) {
        wlr_xwayland_surface_configure(x, request->x, request->y, request->width, request->height);
        return;
    }

    // Geometry is relative to the X root. TVVT owns placement while tiled,
    // maximized, fullscreen or grabbed. Even a denial needs ConfigureNotify.
    if (!view->tiled && !view->zone.width && !view->maximized && !is_fullscreen(view) &&
        view != view->desktop->input.grab) {
        const struct wlr_scene_node* root = &view_output(view)->root->node;
        const struct SizeHints hints = size_hints(view);
        uint32_t scale = view->desktop->x11_scale120;
        if (request->mask & XCB_CONFIG_WINDOW_X)
            view->floating.x = x11_logical(request->x, scale) - root->x - hints.extra_w / 2;
        if (request->mask & XCB_CONFIG_WINDOW_Y)
            view->floating.y =
                x11_logical(request->y, scale) - root->y - hints.extra_h + hints.extra_w / 2;
        if (request->mask & XCB_CONFIG_WINDOW_WIDTH)
            view->floating.width = x11_logical(request->width, scale) + hints.extra_w;
        if (request->mask & XCB_CONFIG_WINDOW_HEIGHT)
            view->floating.height = x11_logical(request->height, scale) + hints.extra_h;
        layout_view(view, false);
    }
    const struct SizeHints limits = size_hints(view);
    configure_xwindow(
        view, clamp_axis(view->box.width, limits.min_w, limits.max_w) - limits.extra_w,
        clamp_axis(view->box.height, limits.min_h, limits.max_h) - limits.extra_h, true);
}

static void position_popup(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, geometry);
    if (window->popup) {
        int x, y;
        wlr_scene_node_coords(&window->popup->node.parent->node, &x, &y);
        uint32_t scale = window->desktop->x11_scale120;
        wlr_scene_node_set_position(&window->popup->node, x11_logical(window->x->x, scale) - x,
                                    x11_logical(window->x->y, scale) - y);
    }
}

static void popup_destroyed(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, popup_destroy);
    wl_list_remove(&window->popup_destroy.link);
    window->popup = NULL;
}

static void associate(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, associate);
    struct wlr_xwayland_surface* x = window->x;
    struct Desktop* desktop = window->desktop;
    if (!x->override_redirect) {
        create_view(desktop, NULL, x);
        return;
    }

    // Keep override-redirect surfaces in their owner's workspace, beneath
    // the panel/lock layers. They never receive tasks or activation rights.
    struct View* owner = x->parent ? x->parent->data : desktop->input.focus;
    struct wlr_scene_tree* parent =
        owner && owner->x11 ? owner->tree : desktop->current->active->windows;
    window->popup = wlr_scene_subsurface_tree_create(parent, x->surface);
    if (!window->popup) {
        wl_resource_post_no_memory(x->surface->resource);
        return;
    }
    subscribe(&window->popup->node.events.destroy, &window->popup_destroy, popup_destroyed);
    position_popup(&window->geometry, NULL);
}

static void dissociate(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, dissociate);
    if (window->popup)
        wlr_scene_node_destroy(&window->popup->node);
    // Managed views have their own dissociate listener.
}

static void refresh_hints(struct XWindow* window) {
    struct View* view = window->x->data;
    if (!view || !view->surface->mapped)
        return;
    reflow(view->space);
    layout_view(view, true);
}

static void size_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, size);
    refresh_hints(window);
}

static void hints_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, hints);
    struct View* view = window->x->data;
    if (view && view == window->desktop->input.focus && !view_accepts_focus(view))
        restore_focus(view_output(view), view);
}

static void decorations_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, decorations);
    refresh_hints(window);
}

static void parent_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, parent);
    struct View* view = window->x->data;
    if (view && view->surface->mapped && parent_view(view))
        place_window(view);
}

static void request_skip(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, skip);
    struct View* view = window->x->data;
    if (!view || !view->surface->mapped)
        return;
    if (window->x->skip_taskbar)
        remove_task(view);
    else if (!view->task)
        add_task(view);
}

static void request_activate(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, activate);
    struct Desktop* desktop = window->desktop;
    struct View* view = window->x->data;
    // EWMH requests have no native activation token. Never let a background
    // X client switch workspaces or take focus from a native application.
    if (view && view->surface->mapped && desktop->input.focus && desktop->input.focus->x11 &&
        view->space == desktop->input.focus->space && !view->space->full) {
        set_minimized(view, false);
        focus_view(desktop, view);
    }
}

static void request_close(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, close);
    wlr_xwayland_surface_close(window->x);
}

static void destroy_window(struct wl_listener* listener, void* data) {
    (void)data;
    struct XWindow* window = wl_container_of(listener, window, destroy);
    wl_list_remove(&window->destroy.link);
    wl_list_remove(&window->associate.link);
    wl_list_remove(&window->dissociate.link);
    wl_list_remove(&window->configure.link);
    wl_list_remove(&window->geometry.link);
    wl_list_remove(&window->size.link);
    wl_list_remove(&window->hints.link);
    wl_list_remove(&window->decorations.link);
    wl_list_remove(&window->parent.link);
    wl_list_remove(&window->skip.link);
    wl_list_remove(&window->activate.link);
    wl_list_remove(&window->close.link);
    free(window);
}

void new_xwindow(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, xwindow);
    struct wlr_xwayland_surface* x = data;
    struct XWindow* window = calloc(1, sizeof(*window));
    if (!window) {
        wl_client_post_no_memory(desktop->xwayland->server->client);
        return;
    }
    window->desktop = desktop;
    window->x = x;
    subscribe(&x->events.destroy, &window->destroy, destroy_window);
    subscribe(&x->events.associate, &window->associate, associate);
    subscribe(&x->events.dissociate, &window->dissociate, dissociate);
    subscribe(&x->events.request_configure, &window->configure, request_configure);
    subscribe(&x->events.set_geometry, &window->geometry, position_popup);
    subscribe(&x->events.set_size_hints, &window->size, size_changed);
    subscribe(&x->events.set_hints, &window->hints, hints_changed);
    subscribe(&x->events.set_decorations, &window->decorations, decorations_changed);
    subscribe(&x->events.set_parent, &window->parent, parent_changed);
    subscribe(&x->events.request_skip_taskbar, &window->skip, request_skip);
    subscribe(&x->events.request_activate, &window->activate, request_activate);
    subscribe(&x->events.request_close, &window->close, request_close);
}
