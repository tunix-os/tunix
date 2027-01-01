// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/xwayland/shell.h>

struct PopupWatch {
    struct Desktop* desktop;
    struct wlr_xdg_popup* popup;
    struct wl_listener commit, destroy, map, unmap;
};

static void retire_popup_watch(struct PopupWatch* pending) {
    wl_list_remove(&pending->commit.link);
    wl_list_remove(&pending->destroy.link);
    if (pending->map.notify) {
        wl_list_remove(&pending->map.link);
        wl_list_remove(&pending->unmap.link);
    }
    free(pending);
}

static void discard_popup(struct wl_listener* listener, void* data) {
    (void)data;
    struct PopupWatch* pending = wl_container_of(listener, pending, destroy);
    retire_popup_watch(pending);
}

static void popup_map(struct wl_listener* listener, void* data) {
    (void)data;
    struct PopupWatch* watch = wl_container_of(listener, watch, map);
    if (watch->popup->seat)
        keyboard_focus(watch->desktop, watch->desktop->input.layer_focus);
}

static void popup_unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct PopupWatch* watch = wl_container_of(listener, watch, unmap);
    if (watch->popup->seat)
        keyboard_focus(watch->desktop, watch->desktop->input.layer_focus);
}

static struct wlr_surface* popup_root(struct wlr_xdg_popup* popup) {
    struct wlr_surface* root = popup->parent;
    while (root) {
        struct wlr_xdg_popup* ancestor = wlr_xdg_popup_try_from_wlr_surface(root);
        if (!ancestor)
            break;
        root = ancestor->parent;
    }
    return root;
}

static void configure_popup(struct wl_listener* listener, void* data) {
    (void)data;
    struct PopupWatch* pending = wl_container_of(listener, pending, commit);
    struct wlr_xdg_popup* popup = pending->popup;
    if (!popup->base->initial_commit)
        return;

    // A layer-shell client can assign the parent after get_popup. By the
    // initial commit, the XDG role is initialized and that parent is known.
    struct wlr_xdg_surface* parent =
        popup->parent ? wlr_xdg_surface_try_from_wlr_surface(popup->parent) : NULL;
    struct wlr_scene_tree* tree = parent ? parent->data : NULL;
    struct wlr_surface* root = popup_root(popup);
    struct wlr_layer_surface_v1* layer =
        root ? wlr_layer_surface_v1_try_from_wlr_surface(root) : NULL;
    struct Panel* panel = layer ? layer->data : NULL;
    if (panel) {
        // Only layer popups need separate keyboard ownership. Keep their
        // listeners through nested maps and unmaps, never on frame commits.
        wl_list_remove(&pending->commit.link);
        wl_list_init(&pending->commit.link);
        subscribe(&popup->base->surface->events.map, &pending->map, popup_map);
        subscribe(&popup->base->surface->events.unmap, &pending->unmap, popup_unmap);
    } else {
        retire_popup_watch(pending);
    }
    struct wlr_xdg_surface* xdg = root ? wlr_xdg_surface_try_from_wlr_surface(root) : NULL;
    struct wlr_scene_tree* base = panel ? panel->scene->tree : xdg ? xdg->data : NULL;
    if (!tree && panel && popup->parent == root)
        tree = base;
    // XDG constrains even a nested popup in the root parent's coordinates.
    if (base && (panel || base->node.data)) {
        struct Output* output = panel ? panel->output : view_output(base->node.data);
        int x, y;
        wlr_scene_node_coords(&base->node, &x, &y);
        struct wlr_box box = output->bounds;
        box.x = output->root->node.x - x;
        box.y = output->root->node.y - y;
        wlr_xdg_popup_unconstrain_from_box(popup, &box);
    }
    if (!tree) {
        wlr_xdg_popup_destroy(popup);
        return;
    }
    popup->base->data = wlr_scene_xdg_surface_create(tree, popup->base);
    if (!popup->base->data) {
        wl_resource_post_no_memory(popup->resource);
        return;
    }
    wlr_xdg_surface_schedule_configure(popup->base);
}

void new_popup(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, popup);
    struct wlr_xdg_popup* popup = data;
    struct PopupWatch* pending = calloc(1, sizeof(*pending));
    if (!pending) {
        wl_resource_post_no_memory(popup->resource);
        return;
    }
    pending->desktop = desktop;
    pending->popup = popup;
    subscribe(&popup->base->surface->events.commit, &pending->commit, configure_popup);
    subscribe(&popup->events.destroy, &pending->destroy, discard_popup);
}

// Keep the last activated window while a launcher owns keyboard input. Closing
// the layer then restores the surviving focus without saving a stale pointer.
static bool accepts_keys(const struct Panel* panel) {
    return panel && panel->output->wlr && panel->mapped &&
           (!panel->launcher || panel == launcher_focus(panel->output->desktop)) &&
           panel->scene->tree->node.parent->node.enabled &&
           panel->surface->current.keyboard_interactive !=
               ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
}

// The XDG grab forwards keys to the seat's existing focus. An ordinary
// application already owns it, but a panel normally leaves it with another
// client. Only the private panel connection can request this transfer.
static struct wlr_xdg_popup_grab* panel_grab(struct Desktop* desktop) {
    struct wlr_seat* seat = desktop->input.seat;
    if (!desktop->panel_child.connection || !wlr_seat_keyboard_has_grab(seat))
        return NULL;
    struct wlr_xdg_popup_grab* grab;
    wl_list_for_each(grab, &desktop->xdg->popup_grabs, link) {
        if (seat->keyboard_state.grab == &grab->keyboard_grab &&
            grab->client == desktop->panel_child.connection)
            return grab;
    }
    return NULL;
}

static struct wlr_surface* popup_target(struct wlr_xdg_popup_grab* grab) {
    // Newest first. An unmap runs before wlroots unlinks the popup, so
    // skip it when returning to the surrounding menu.
    struct wlr_xdg_popup* popup;
    wl_list_for_each(popup, &grab->popups, grab_link) {
        if (!popup->base->surface->mapped || popup->base->client->client != grab->client)
            continue;
        struct wlr_surface* root = popup_root(popup);
        struct wlr_layer_surface_v1* layer =
            root ? wlr_layer_surface_v1_try_from_wlr_surface(root) : NULL;
        return layer && accepts_keys(layer->data) ? popup->base->surface : NULL;
    }
    return NULL;
}

static void begin_popup_input(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, keyboard_grab_begin);
    // No keys to the underlying app while the popup waits for its first map.
    if (panel_grab(desktop))
        wlr_seat_keyboard_clear_focus(desktop->input.seat);
}

static void end_popup_input(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, keyboard_grab_end);
    // The previous application may have closed or changed workspaces.
    keyboard_focus(desktop, desktop->input.layer_focus);
}

void watch_popup_grabs(struct Desktop* desktop) {
    subscribe(&desktop->input.seat->events.keyboard_grab_begin, &desktop->keyboard_grab_begin,
              begin_popup_input);
    subscribe(&desktop->input.seat->events.keyboard_grab_end, &desktop->keyboard_grab_end,
              end_popup_input);
}

void keyboard_focus(struct Desktop* desktop, struct Panel* clicked) {
    struct Input* input = &desktop->input;
    struct Panel* choice = accepts_keys(clicked) ? clicked : NULL;
    struct Output* output = desktop->current;
    if (output) {
        struct Panel* panel;
        int highest = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
        wl_list_for_each(panel, &output->panels, link) {
            const struct wlr_layer_surface_v1_state* state = &panel->surface->current;
            if ((int)state->layer >= highest && accepts_keys(panel) &&
                state->keyboard_interactive ==
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
                highest = state->layer;
                choice = panel;
            }
        }
    }
    // An opening owns focus even while its requested surface is pending.
    if (desktop->launcher)
        choice = launcher_focus(desktop);
    input->layer_focus = choice;
    if (desktop->overview || desktop->prompt || desktop->region || desktop->idle.parked ||
        desktop->idle.locking)
        return;
    struct wlr_xdg_popup_grab* grab = panel_grab(desktop);
    struct wlr_surface* target = grab                ? popup_target(grab)
                                 : choice            ? choice->surface->surface
                                 : desktop->launcher ? NULL
                                 : input->focus      ? input->focus->surface
                                                     : NULL;
    if (target == input->seat->keyboard_state.focused_surface)
        return;
    struct wlr_keyboard* keyboard = wlr_seat_get_keyboard(input->seat);
    if (keyboard && target && target->mapped)
        enter_keyboard(desktop, target, grab != NULL);
    else if (grab)
        wlr_seat_keyboard_clear_focus(input->seat);
    else
        wlr_seat_keyboard_notify_clear_focus(input->seat);
}

void focus_panel_at(struct Desktop* desktop, struct wlr_scene_node* node) {
    while (node) {
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            struct Panel* panel;
            wl_list_for_each(panel, &output->panels, link) {
                if (node == &panel->scene->tree->node) {
                    if (accepts_keys(panel)) {
                        desktop->current = output;
                        keyboard_focus(desktop, panel);
                    }
                    return;
                }
            }
        }
        node = node->parent ? &node->parent->node : NULL;
    }
    keyboard_focus(desktop, NULL);
}

// Layer requests and margins are wire-sized. Use wide arithmetic and intersect
// with the monitor so conflicting struts cannot wrap a terminal's geometry.
static int within(int64_t value, int low, int high) {
    return value < low ? low : value > high ? high : (int)value;
}

static int place(int extent, int32_t before, int32_t after, bool start, bool end,
                 unsigned requested, int* size) {
    const int64_t available = (int64_t)extent - before - after;
    *size = within(requested ? (int64_t)requested : available, 1, extent);
    if (start == end)
        return requested ? (extent - *size) / 2 : within(before, 0, extent - *size);
    return within(start ? (int64_t)before : (int64_t)extent - after - *size, 0, extent - *size);
}

static void layout_panel(struct Panel* panel, struct wlr_box* usable) {
    struct wlr_layer_surface_v1* surface = panel->surface;
    const struct wlr_layer_surface_v1_state* state = &surface->current;
    struct wlr_box bounds = state->exclusive_zone < 0 ? panel->output->bounds : *usable;
    int width, height;
    const int x =
        place(bounds.width, state->margin.left, state->margin.right,
              state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT,
              state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT, state->desired_width, &width);
    const int y =
        place(bounds.height, state->margin.top, state->margin.bottom,
              state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP,
              state->anchor & ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM, state->desired_height, &height);
    struct wlr_scene_node* node = &panel->scene->tree->node;
    struct wlr_scene_tree* plane = panel->output->planes[state->layer];
    if (node->parent != plane)
        wlr_scene_node_reparent(node, plane);
    wlr_scene_node_set_position(node, bounds.x + x, bounds.y + y);
    if (width != panel->width || height != panel->height) {
        wlr_layer_surface_v1_configure(surface, width, height);
        panel->width = width;
        panel->height = height;
    }
    if (!panel->mapped || state->exclusive_zone <= 0 || !plane->node.enabled)
        return;
    const int64_t zone = state->exclusive_zone;
    switch (wlr_layer_surface_v1_get_exclusive_edge(surface)) {
    case WLR_EDGE_TOP: {
        int used = within(zone + state->margin.top, 0, usable->height - 1);
        usable->y += used;
        usable->height -= used;
        break;
    }
    case WLR_EDGE_BOTTOM:
        usable->height -= within(zone + state->margin.bottom, 0, usable->height - 1);
        break;
    case WLR_EDGE_LEFT: {
        int used = within(zone + state->margin.left, 0, usable->width - 1);
        usable->x += used;
        usable->width -= used;
        break;
    }
    case WLR_EDGE_RIGHT:
        usable->width -= within(zone + state->margin.right, 0, usable->width - 1);
        break;
    default:
        break;
    }
}

void arrange_layers(struct Output* output) {
    wlr_scene_node_set_enabled(&output->planes[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->node,
                               !output->active->full);
    struct wlr_box usable = output->bounds;
    // Compute struts first, then place ordinary surfaces in the final work area.
    for (int exclusive = 1; exclusive >= 0; --exclusive) {
        for (int plane = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY; plane >= 0; --plane) {
            struct Panel* panel;
            wl_list_for_each(panel, &output->panels, link) {
                const struct wlr_layer_surface_v1_state* state = &panel->surface->current;
                if (panel->surface->initialized && (int)state->layer == plane &&
                    (state->exclusive_zone > 0) == exclusive)
                    layout_panel(panel, &usable);
            }
        }
    }
    output->usable = usable;
    if (output->desktop->layout_observers)
        queue_layout_report(output->desktop);
    if (output == output->desktop->current || panel_grab(output->desktop))
        keyboard_focus(output->desktop, output->desktop->input.layer_focus);
}

static void panel_commit(struct wl_listener* listener, void* data) {
    (void)data;
    struct Panel* panel = wl_container_of(listener, panel, commit);
    if (panel->launcher && panel->mapped)
        launcher_commit(panel);
    if (panel->output->desktop->panel_probe)
        ++panel->output->desktop->panel_commits;
    if (panel->surface->initial_commit || panel->surface->current.committed)
        arrange(panel->output);
}

static void panel_map(struct wl_listener* listener, void* data) {
    (void)data;
    struct Panel* panel = wl_container_of(listener, panel, map);
    panel->mapped = true;
    if (panel->launcher)
        map_launcher(panel);
    // Only the supervised panel connection can bind layer-shell.
    if (!panel->output->desktop->panel_mapped)
        probe_panel_map(panel->output->desktop);
    panel->output->desktop->panel_mapped = true;
    arrange(panel->output);
}

static void panel_unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct Panel* panel = wl_container_of(listener, panel, unmap);
    panel->mapped = false;
    panel->launcher_layer = 0;
    if (panel == launcher_focus(panel->output->desktop))
        close_launcher(panel->output->desktop);
    arrange(panel->output);
    panel->width = panel->height = 0;
}

static void panel_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct Panel* panel = wl_container_of(listener, panel, destroy);
    struct Output* output = panel->output;
    wl_list_remove(&panel->commit.link);
    wl_list_remove(&panel->map.link);
    wl_list_remove(&panel->unmap.link);
    wl_list_remove(&panel->destroy.link);
    wl_list_remove(&panel->link);
    panel->surface->data = NULL;
    if (output->desktop->input.layer_focus == panel)
        output->desktop->input.layer_focus = NULL;
    free(panel);
    arrange(output);
}

void new_panel(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, layer);
    struct wlr_layer_surface_v1* surface = data;
    struct Output* output = desktop->current;
    if (surface->output)
        output = surface->output->data;
    else if (desktop->primary && surface->pending.layer != ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY)
        output = desktop->primary;
    if (!output || !output->wlr) {
        wlr_layer_surface_v1_destroy(surface);
        return;
    }
    if (desktop->panel_probe)
        probe_panel_layer(desktop->panel_probe);
    struct Panel* panel = calloc(1, sizeof(*panel));
    if (panel)
        panel->scene =
            wlr_scene_layer_surface_v1_create(output->planes[surface->pending.layer], surface);
    if (!panel || !panel->scene) {
        free(panel);
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    panel->output = output;
    panel->surface = surface;
    panel->launcher = !strncmp(surface->namespace, "tvvt-launcher-", sizeof("tvvt-launcher-") - 1);
    surface->data = panel;
    surface->output = output->wlr;
    wl_list_insert(output->panels.prev, &panel->link);
    subscribe(&surface->surface->events.commit, &panel->commit, panel_commit);
    subscribe(&surface->surface->events.map, &panel->map, panel_map);
    subscribe(&surface->surface->events.unmap, &panel->unmap, panel_unmap);
    subscribe(&surface->events.destroy, &panel->destroy, panel_destroy);
}

bool visible_global(const struct wl_client* client, const struct wl_global* global, void* data) {
    const struct Desktop* desktop = data;
    // X11 window/surface serials are meaningful only to the supervised server.
    if (desktop->xwayland && desktop->xwayland->shell_v1 &&
        global == desktop->xwayland->shell_v1->global)
        return desktop->xwayland->server && client == desktop->xwayland->server->client;
    // Time only the supervised connection. Public clients may also enumerate
    // the registry before the panel starts and cannot bind this global.
    if (desktop->panel_probe && client == desktop->panel_child.connection &&
        global == desktop->layer_shell->global)
        probe_panel_registry(desktop->panel_probe);
    if (private_lock(desktop, global) || global == desktop->shell_api ||
        global == desktop->spaces->global || global == desktop->layer_shell->global ||
        global == desktop->tasks->global)
        return client == desktop->panel_child.connection;
    return true;
}
