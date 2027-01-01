// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

static void focus_remaining(struct View* view);

const char* view_title(const struct View* view) {
    return view->x11 ? view->x11->title : view->toplevel->title;
}

const char* view_app_id(const struct View* view) {
    return view->x11 ? view->x11->class ?: view->x11->instance : view->toplevel->app_id;
}

struct wlr_box view_geometry(const struct View* view) {
    if (view->x11)
        return (struct wlr_box){0, 0, view->surface->current.width, view->surface->current.height};
    return view->toplevel->base->geometry;
}

void close_view(struct View* view) {
    if (view->x11)
        wlr_xwayland_surface_close(view->x11);
    else
        wlr_xdg_toplevel_send_close(view->toplevel);
}

static void activate_view(struct View* view, bool active) {
    if (view->x11) {
        if (active)
            wlr_xwayland_surface_restack(view->x11, NULL, XCB_STACK_MODE_ABOVE);
        wlr_xwayland_surface_activate(view->x11, active);
    } else {
        wlr_xdg_toplevel_set_activated(view->toplevel, active);
    }
    paint_frame(view);
    publish_task(view);
}

void focus_view(struct Desktop* desktop, struct View* view) {
    view = modal_target(view);
    repick_pointer(desktop);
    if (view && (!view_output(view)->wlr || !view->surface->mapped))
        return;
    if (view && !view_accepts_focus(view)) {
        wlr_scene_node_raise_to_top(&view->tree->node);
        return;
    }
    if (view && !view->background) {
        show_workspace(view->space);
        if (!desktop->input.cycle_modifiers) {
            wl_list_remove(&view->recent);
            wl_list_insert(&view->space->recent, &view->recent);
        }
    }
    if (desktop->input.focus != view) {
        struct View* previous = desktop->input.focus;
        desktop->input.focus = view;
        if (previous) {
            previous->feedback_ns = 0;
            activate_view(previous, false);
        }
        if (view)
            activate_view(view, true);
    }
    if (!view) {
        keyboard_focus(desktop, NULL);
        return;
    }
    struct Output* output = view_output(view);
    desktop->current = output;
    if (!view->background && output->terminal_above) {
        output->terminal_above = false;
        wlr_scene_node_place_below(&output->background->node, &output->stack->node);
    }
    if (!view->background)
        wlr_scene_node_raise_to_top(&view->tree->node);
    keyboard_focus(desktop, NULL);
}

void toggle_terminal(struct Desktop* desktop) {
    struct Output* output = desktop->current;
    if (!output || !output->wlr || !terminal_enabled(desktop) || !output->terminal ||
        !output->terminal->surface->mapped)
        return;
    if (output->active->full)
        set_fullscreen(output->active->full, false);
    output->terminal_above = !output->terminal_above;
    if (output->terminal_above) {
        wlr_scene_node_place_above(&output->background->node, &output->stack->node);
        focus_view(desktop, output->terminal);
    } else {
        wlr_scene_node_place_below(&output->background->node, &output->stack->node);
        focus_remaining(output->terminal);
    }
}

// Constrain only the displayed box. A trip to a smaller monitor, a temporary
// panel or a scale change must not destroy the preferred floating geometry.
// If the client's minimum cannot fit, keep the origin (and title) reachable.
static void fit_axis(int* origin, int* extent, int start, int available, int minimum, int maximum) {
    const int bound = available < maximum ? available : maximum;
    *extent = clamp_axis(*extent, minimum, bound < minimum ? minimum : bound);
    *origin = clamp_axis(*origin, start, start + (available > *extent ? available - *extent : 0));
}

void layout_view(struct View* view, bool configure) {
    struct Desktop* desktop = view->desktop;
    struct Output* output = view_output(view);
    const struct SizeHints limits = size_hints(view);
    const struct wlr_box previous = view->box;
    view->box = view->floating;
    if (is_fullscreen(view)) {
        view->box = view_output(view)->bounds;
    } else if (view->maximized) {
        view->box = output->usable;
    } else if (view->tiled) {
        view->box = view->tile.box;
    } else if (view->zone.width) {
        view->box = zone_box(output, view->zone);
    } else {
        const struct wlr_box work = output->usable;
        fit_axis(&view->box.x, &view->box.width, work.x, work.width, limits.min_w, limits.max_w);
        fit_axis(&view->box.y, &view->box.height, work.y, work.height, limits.min_h, limits.max_h);
    }
    wlr_scene_node_set_position(&view->tree->node, view->box.x, view->box.y);
    const int border = framed(view) ? desktop->decor_theme.border : 0;
    const int title = framed(view) ? desktop->decor_theme.title_height : 0;
    wlr_scene_node_set_position(&view->content->node, border, border + title);
    if (configure) {
        int w = clamp_axis(view->box.width, limits.min_w, limits.max_w) - limits.extra_w;
        int h = clamp_axis(view->box.height, limits.min_h, limits.max_h) - limits.extra_h;
        if (view->x11) {
            configure_xwindow(view, w, h, false);
        } else {
            // Size and decoration configure share an XDG serial. Paint new
            // extents only after the client commits the acknowledged mode.
            struct wlr_xdg_toplevel_configure* pending = &view->toplevel->scheduled;
            uint32_t tiled =
                !view->maximized && !is_fullscreen(view) && (view->zone.width || view->tiled)
                    ? WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT
                    : 0;
            if (pending->tiled != tiled)
                wlr_xdg_toplevel_set_tiled(view->toplevel, tiled);
            if (w != pending->width || h != pending->height)
                wlr_xdg_toplevel_set_size(view->toplevel, w, h);
        }
    }
    paint_frame(view);
    // A buffer commit with unchanged geometry needs no overlap work.
    if (desktop->overlap_observers && view->space == output->active &&
        !wlr_box_equal(&previous, &view->box))
        queue_layout_report(desktop);
}

void set_fullscreen(struct View* view, bool active) {
    struct Desktop* desktop = view->desktop;
    if (view->background || (view->space->full == view) == active)
        return;
    if (active)
        set_minimized(view, false);
    if (desktop->input.grab == view)
        end_grab(desktop);
    if (active && view->space->full)
        set_fullscreen(view->space->full, false);
    view->space->full = active ? view : NULL;
    wlr_scene_node_reparent(&view->tree->node,
                            active ? view->space->fullscreen : view->space->windows);
    if (view->x11)
        wlr_xwayland_surface_set_fullscreen(view->x11, active);
    else
        wlr_xdg_toplevel_set_fullscreen(view->toplevel, active);
    layout_view(view, true);
    arrange(view_output(view));
    publish_task(view);
}

void notify_maximized(struct View* view) {
    if (view->x11)
        wlr_xwayland_surface_set_maximized(view->x11, view->maximized, view->maximized);
    else
        wlr_xdg_toplevel_set_maximized(view->toplevel, view->maximized);
}

void set_maximized(struct View* view, bool active) {
    if (view->background || view->maximized == active)
        return;
    if (view->desktop->input.grab == view)
        end_grab(view->desktop);
    view->maximized = active;
    notify_maximized(view);
    layout_view(view, true);
    publish_task(view);
}

static void focus_remaining(struct View* view) {
    struct Desktop* desktop = view->desktop;
    if (desktop->input.focus != view)
        return;
    restore_focus(view_output(view), view);
}

void set_minimized(struct View* view, bool active) {
    if (view->background || view->minimized == active)
        return;
    if (active && is_fullscreen(view))
        set_fullscreen(view, false);
    if (active && view->desktop->input.grab == view)
        end_grab(view->desktop);
    view->minimized = active;
    if (view->x11)
        wlr_xwayland_surface_set_minimized(view->x11, active);
    reflow(view->space);
    wlr_scene_node_set_enabled(&view->tree->node, !active);
    repick_pointer(view->desktop);
    if (active)
        focus_remaining(view);
    publish_task(view);
}

static void view_commit(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, commit);
    if (view->toplevel && view->toplevel->base->initial_commit) {
        find_legacy_frame(view);
        if (view->decoration)
            select_decoration(view);
        if (view->background) {
            arrange(view_output(view));
        } else {
            place_window(view);
            if (view->toplevel->requested.maximized)
                set_maximized(view, true);
            if (view->toplevel->requested.fullscreen)
                set_fullscreen(view, true);
        }
    } else if (!view->background && view->surface->mapped) {
        if (view->space->binary) {
            const struct SizeHints hints = size_hints(view);
            if (view->last_min_w != hints.min_w || view->last_min_h != hints.min_h ||
                view->last_max_w != hints.max_w || view->last_max_h != hints.max_h) {
                view->last_min_w = hints.min_w;
                view->last_min_h = hints.min_h;
                view->last_max_w = hints.max_w;
                view->last_max_h = hints.max_h;
                reflow(view->space);
            }
        }
        // Size frames from acknowledged content, including fixed-size clients.
        layout_view(view, false);
    }
    const struct wlr_surface_state* current = &view->surface->current;
    if (view->content_width != current->width || view->content_height != current->height ||
        (current->committed & WLR_SURFACE_STATE_INPUT_REGION)) {
        view->content_width = current->width;
        view->content_height = current->height;
        repick_pointer(view->desktop);
    }
    if (view->desktop->overview)
        preview_commit(view);
    if (view->feedback_ns && view->surface->mapped &&
        pixman_region32_not_empty(&view->surface->buffer_damage)) {
        struct Output* output = view_output(view);
        if (output && output->native && view == view->desktop->input.focus)
            native_feedback(output->native, view->feedback_ns);
        view->feedback_ns = 0;
    }
    struct FrameProbe* probe = &view->desktop->probe;
    if (probe->target == view && probe->pending.commit && !probe->pending.uploaded)
        probe->pending.uploaded = probe_clock();
}

static void view_map(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, map);
    if (view->x11) {
        place_window(view);
        if (view->x11->maximized_horz && view->x11->maximized_vert)
            set_maximized(view, true);
        if (view->x11->fullscreen)
            set_fullscreen(view, true);
    }
    if (!view->background && view->desktop->trace_launcher)
        trace_launcher(view->desktop, 'V');
    wlr_scene_node_set_enabled(&view->tree->node, !view->minimized);
    if (!view->background) {
        if (wl_list_empty(&view->recent))
            wl_list_insert(&view->space->recent, &view->recent);
        reflow(view->space);
        add_task(view);
        refresh_overview(view->desktop);
    }
    // The connector can disappear between configure and the first buffer.
    // Its terminal stays in the parked scene while its workspaces migrate.
    struct Output* output = view_output(view);
    if (!output->wlr || view->minimized || (view->space && view->space != output->active) ||
        (output->active->full && !is_fullscreen(view)))
        return;
    if (view->background && (!terminal_enabled(view->desktop) || view->desktop->input.focus ||
                             output != view->desktop->current))
        return;
    focus_view(view->desktop, view);
}

static void view_unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, unmap);
    struct Desktop* desktop = view->desktop;
    if (desktop->input.grab == view)
        end_grab(desktop);
    if (is_fullscreen(view)) {
        view->space->full = NULL;
        wlr_scene_node_reparent(&view->tree->node, view->space->windows);
        arrange(view_output(view));
    }
    untile(view);
    wl_list_remove(&view->recent);
    wl_list_init(&view->recent);
    reflow(view->space);
    remove_task(view);
    refresh_overview(desktop);
    focus_remaining(view);
    view->minimized = view->maximized = false;
    wlr_scene_node_set_enabled(&view->tree->node, false);
    repick_pointer(desktop);
}

static void view_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, destroy);
    if (view->x11)
        view->x11->data = NULL;
    // A toplevel can be destroyed between its initial configure and map.
    if (is_fullscreen(view)) {
        view->space->full = NULL;
        arrange(view_output(view));
    }
    if (view_output(view)->terminal == view) {
        view_output(view)->terminal = NULL;
        announce_outputs(view->desktop);
    }
    if (view->desktop->input.last_title == view)
        view->desktop->input.last_title = NULL;
    if (view->desktop->probe.target == view)
        view->desktop->probe.target = NULL;
    if (view->trace_commit.notify)
        wl_list_remove(&view->trace_commit.link);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->fullscreen.link);
    wl_list_remove(&view->maximize.link);
    wl_list_remove(&view->minimize.link);
    wl_list_remove(&view->move.link);
    wl_list_remove(&view->resize.link);
    wl_list_remove(&view->title.link);
    wl_list_remove(&view->app_id.link);
    if (view->legacy_frame)
        wl_list_remove(&view->legacy_destroy.link);
    if (view->decoration) {
        wl_list_remove(&view->decoration_mode.link);
        wl_list_remove(&view->decoration_destroy.link);
    }
    remove_task(view);
    wlr_scene_node_destroy(&view->tree->node);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->link);
    forget_workspace(view);
    free(view);
}

static void view_fullscreen(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, fullscreen);
    if (view->x11) {
        if (view->surface->mapped && !view->minimized)
            set_fullscreen(view, view->x11->fullscreen);
    } else if (view_ready(view)) {
        set_fullscreen(view, view->toplevel->requested.fullscreen);
        if (is_fullscreen(view) && view->surface->mapped)
            focus_view(view->desktop, view);
        wlr_xdg_surface_schedule_configure(view->toplevel->base);
    }
}

static void view_maximize(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, maximize);
    if (view->x11) {
        if (view->surface->mapped)
            set_maximized(view, view->x11->maximized_horz && view->x11->maximized_vert);
        return;
    }
    if (!view_ready(view))
        return;
    set_maximized(view, view->toplevel->requested.maximized);
    wlr_xdg_surface_schedule_configure(view->toplevel->base);
}

static void view_minimize(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, minimize);
    const struct wlr_xwayland_minimize_event* event = data;
    set_minimized(view, !view->x11 || event->minimize);
}

static bool valid_grab(struct View* view, struct wlr_seat_client* client, uint32_t serial) {
    struct wlr_seat* seat = view->desktop->input.seat;
    struct wlr_surface* origin = seat->pointer_state.focused_surface;
    // Client-side chrome may use subsurfaces. Require the same toplevel
    // and the live implicit grab that produced the request's serial.
    if (!origin || wlr_surface_get_root_surface(origin) != view->surface)
        return false;
    // EWMH moveresize carries no Wayland serial. All X clients share one
    // wl_client, so validate the particular focused window and button grab.
    if (view->x11)
        return view == view->desktop->input.focus && !wlr_seat_pointer_has_grab(seat) &&
               wlr_seat_validate_pointer_grab_serial(seat, origin, seat->pointer_state.grab_serial);
    return client && client->seat == seat && seat->pointer_state.focused_client == client &&
           wlr_seat_validate_pointer_grab_serial(seat, origin, serial);
}

static void view_move(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, move);
    struct wlr_xdg_toplevel_move_event* event = data;
    if (view->x11 ? valid_grab(view, NULL, 0) : valid_grab(view, event->seat, event->serial))
        begin_grab(view, 0);
}

static void view_resize(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, resize);
    struct wlr_xdg_toplevel_resize_event* event = data;
    const struct wlr_xwayland_resize_event* resize = data;
    const uint32_t edges = view->x11 ? resize->edges : event->edges;
    if (edges &&
        (view->x11 ? valid_grab(view, NULL, 0) : valid_grab(view, event->seat, event->serial)))
        begin_grab(view, edges);
}

void new_view(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, toplevel);
    create_view(desktop, data, NULL);
}

void create_view(struct Desktop* desktop, struct wlr_xdg_toplevel* toplevel,
                 struct wlr_xwayland_surface* x11) {
    struct wlr_surface* surface = x11 ? x11->surface : toplevel->base->surface;
    struct View* view = calloc(1, sizeof(*view));
    if (!view || desktop->last_view == UINT64_MAX) {
        free(view);
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    view->id = ++desktop->last_view;
    view->desktop = desktop;
    view->surface = surface;
    view->x11 = x11;
    view->toplevel = toplevel;
    struct Output* output = desktop->current;
    struct Output* candidate;
    wl_list_for_each(candidate, &desktop->outputs, link) {
        if (toplevel && !candidate->terminal &&
            candidate->terminal_child.connection == wl_resource_get_client(toplevel->resource)) {
            view->background = true;
            view->monitor = output = candidate;
            break;
        }
    }
    if (!view->background)
        view->space = output->active;
    view->tree =
        wlr_scene_tree_create(view->background ? output->background : view->space->windows);
    if (view->tree)
        view->content = x11 ? wlr_scene_subsurface_tree_create(view->tree, surface)
                            : wlr_scene_xdg_surface_create(view->tree, toplevel->base);
    if (!view->content) {
        if (view->tree)
            wlr_scene_node_destroy(&view->tree->node);
        free(view);
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    wl_list_insert(&desktop->views, &view->link);
    track_workspace(view);
    view->tree->node.data = view;
    wlr_scene_node_set_enabled(&view->tree->node, false);
    if (x11)
        x11->data = view;
    else
        toplevel->base->data = view->content;
    view->content->node.data = view;
    if (view->background) {
        output->terminal = view;
        announce_outputs(desktop);
    }
    if (desktop->probe.rows)
        subscribe(&surface->events.client_commit, &view->trace_commit, probe_commit);
    subscribe(&surface->events.commit, &view->commit, view_commit);
    subscribe(&surface->events.map, &view->map, view_map);
    subscribe(&surface->events.unmap, &view->unmap, view_unmap);
    if (x11) {
        subscribe(&x11->events.dissociate, &view->destroy, view_destroy);
        subscribe(&x11->events.request_fullscreen, &view->fullscreen, view_fullscreen);
        subscribe(&x11->events.request_maximize, &view->maximize, view_maximize);
        subscribe(&x11->events.request_minimize, &view->minimize, view_minimize);
        subscribe(&x11->events.request_move, &view->move, view_move);
        subscribe(&x11->events.request_resize, &view->resize, view_resize);
        subscribe(&x11->events.set_title, &view->title, title_changed);
        subscribe(&x11->events.set_class, &view->app_id, app_id_changed);
        return;
    }
    subscribe(&toplevel->events.destroy, &view->destroy, view_destroy);
    subscribe(&toplevel->events.request_fullscreen, &view->fullscreen, view_fullscreen);
    subscribe(&toplevel->events.request_maximize, &view->maximize, view_maximize);
    subscribe(&toplevel->events.request_minimize, &view->minimize, view_minimize);
    subscribe(&toplevel->events.request_move, &view->move, view_move);
    subscribe(&toplevel->events.request_resize, &view->resize, view_resize);
    subscribe(&toplevel->events.set_title, &view->title, title_changed);
    subscribe(&toplevel->events.set_app_id, &view->app_id, app_id_changed);
}
