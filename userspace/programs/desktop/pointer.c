// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/types/wlr_keyboard_shortcuts_inhibit_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_relative_pointer_v1.h>
#include <wlr/util/region.h>

static void forget_constraint(struct Input* input) {
    wl_list_remove(&input->constraint_destroy.link);
    wl_list_remove(&input->constraint_region.link);
    input->constraint = NULL;
}

static void constraint_destroyed(struct wl_listener* listener, void* data) {
    (void)data;
    struct Input* input = wl_container_of(listener, input, constraint_destroy);
    forget_constraint(input);
}

static void region_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.constraint_region);
    refresh_constraints(desktop);
}

static const pixman_region32_t* region(struct wlr_pointer_constraint_v1* constraint) {
    // With a null region wlroots 0.20 initially leaves the computed
    // intersection empty until the next surface commit. Such clients
    // already mean the whole current input region, including on a still frame.
    return pixman_region32_not_empty(&constraint->current.region)
               ? &constraint->region
               : &constraint->surface->input_region;
}

void refresh_constraints(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    struct wlr_seat_pointer_state* pointer = &input->seat->pointer_state;
    struct wlr_surface* surface = pointer->focused_surface;
    struct wlr_pointer_constraint_v1* next = NULL;
    if (surface && !desktop->prompt && !desktop->region && !desktop->overview && !input->grab &&
        !input->seat->drag && surface == input->seat->keyboard_state.focused_surface) {
        next = wlr_pointer_constraints_v1_constraint_for_surface(input->constraints, surface,
                                                                 input->seat);
        if (next && !pixman_region32_contains_point(region(next), pointer->sx, pointer->sy, NULL))
            next = NULL;
    }
    if (input->constraint == next)
        return;
    if (input->constraint) {
        struct wlr_pointer_constraint_v1* old = input->constraint;
        forget_constraint(input);
        // A one-shot constraint can free itself here.
        wlr_pointer_constraint_v1_send_deactivated(old);
    }
    if (next) {
        input->constraint = next;
        subscribe(&next->events.destroy, &input->constraint_destroy, constraint_destroyed);
        subscribe(&next->events.set_region, &input->constraint_region, region_changed);
        wlr_pointer_constraint_v1_send_activated(next);
    }
}

static void inhibitor_destroyed(struct wl_listener* listener, void* data) {
    (void)data;
    struct Input* input = wl_container_of(listener, input, inhibitor_destroy);
    wl_list_remove(&listener->link);
    input->inhibited = false;
}

static void refresh_focus(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    if (input->inhibited)
        wl_list_remove(&input->inhibitor_destroy.link);
    input->inhibited = false;
    struct wlr_keyboard_shortcuts_inhibitor_v1* inhibitor;
    wl_list_for_each(inhibitor, &input->inhibitors->inhibitors, link) {
        bool focused = inhibitor->seat == input->seat && !desktop->prompt && !desktop->region &&
                       !desktop->overview &&
                       inhibitor->surface == input->seat->keyboard_state.focused_surface;
        if (focused && !inhibitor->active)
            wlr_keyboard_shortcuts_inhibitor_v1_activate(inhibitor);
        else if (!focused && inhibitor->active)
            wlr_keyboard_shortcuts_inhibitor_v1_deactivate(inhibitor);
        if (focused) {
            subscribe(&inhibitor->events.destroy, &input->inhibitor_destroy, inhibitor_destroyed);
            input->inhibited = true;
        }
    }
    refresh_constraints(desktop);
}

static void key_focus(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.key_focus);
    refresh_focus(desktop);
}

static void pointer_focus(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.pointer_focus);
    refresh_constraints(desktop);
}

static void inhibit(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.inhibit);
    refresh_focus(desktop);
}

static void constrain(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.constrain);
    refresh_constraints(desktop);
}

void move_pointer(struct Desktop* desktop, struct wlr_input_device* device, uint32_t time,
                  double dx, double dy, double raw_dx, double raw_dy) {
    struct Input* input = &desktop->input;
    if (!input->grab && !input->grab_button && !desktop->prompt && !desktop->region &&
        !desktop->overview)
        wlr_relative_pointer_manager_v1_send_relative_motion(
            input->relative, input->seat, (uint64_t)time * 1000, dx, dy, raw_dx, raw_dy);
    if (input->constraint) {
        struct wlr_seat_pointer_state* pointer = &input->seat->pointer_state;
        double x, y;
        if (input->constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED ||
            !wlr_region_confine(region(input->constraint), pointer->sx, pointer->sy,
                                pointer->sx + dx, pointer->sy + dy, &x, &y))
            return;
        dx = x - pointer->sx;
        dy = y - pointer->sy;
    }
    wlr_cursor_move(input->cursor, device, dx, dy);
    update_pointer(desktop, time);
    if (!input->constraint && !wl_list_empty(&input->constraints->constraints))
        refresh_constraints(desktop);
}

static void primary(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.primary);
    struct wlr_seat_request_set_primary_selection_event* event = data;
    struct wlr_seat* seat = desktop->input.seat;
    if (seat->keyboard_state.focused_client &&
        wlr_seat_client_validate_event_serial(seat->keyboard_state.focused_client, event->serial))
        wlr_seat_set_primary_selection(seat, event->source, event->serial);
}

static void request_drag(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.request_drag);
    struct wlr_seat_request_start_drag_event* event = data;
    struct wlr_seat* seat = desktop->input.seat;
    if (!desktop->prompt && !desktop->region && !desktop->overview && !desktop->input.grab &&
        !seat->drag && event->drag->seat_client == seat->pointer_state.focused_client &&
        wlr_seat_validate_pointer_grab_serial(seat, event->origin, event->serial)) {
        wlr_seat_start_pointer_drag(seat, event->drag, event->serial);
    } else if (event->drag->source)
        wlr_data_source_destroy(event->drag->source);
}

static void drag_end(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.drag_end);
    wl_list_remove(&listener->link);
    struct Input* input = &desktop->input;
    if (input->drag_tree) {
        wlr_scene_node_destroy(&input->drag_tree->node);
        input->drag_tree = NULL;
    }
    schedule_spaces(desktop);
}

static void start_drag(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.start_drag);
    struct wlr_drag* drag = data;
    struct Input* input = &desktop->input;
    subscribe(&drag->events.destroy, &input->drag_end, drag_end);
    refresh_constraints(desktop);
    if (drag->icon && (input->drag_tree = wlr_scene_tree_create(&desktop->scene->tree))) {
        wlr_scene_drag_icon_create(input->drag_tree, drag->icon);
        wlr_scene_node_set_position(&input->drag_tree->node, input->cursor->x, input->cursor->y);
    }
}

bool start_protocols(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    input->inhibitors = wlr_keyboard_shortcuts_inhibit_v1_create(desktop->display);
    input->constraints = wlr_pointer_constraints_v1_create(desktop->display);
    input->relative = wlr_relative_pointer_manager_v1_create(desktop->display);
    if (!input->inhibitors || !input->constraints || !input->relative ||
        !wlr_primary_selection_v1_device_manager_create(desktop->display))
        return false;
    subscribe(&input->inhibitors->events.new_inhibitor, &input->inhibit, inhibit);
    subscribe(&input->constraints->events.new_constraint, &input->constrain, constrain);
    subscribe(&input->seat->keyboard_state.events.focus_change, &input->key_focus, key_focus);
    subscribe(&input->seat->pointer_state.events.focus_change, &input->pointer_focus,
              pointer_focus);
    subscribe(&input->seat->events.request_set_primary_selection, &input->primary, primary);
    subscribe(&input->seat->events.request_start_drag, &input->request_drag, request_drag);
    subscribe(&input->seat->events.start_drag, &input->start_drag, start_drag);
    return true;
}

void stop_protocols(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    if (!input->inhibit.notify)
        return;
    wl_list_remove(&input->inhibit.link);
    wl_list_remove(&input->constrain.link);
    wl_list_remove(&input->key_focus.link);
    wl_list_remove(&input->pointer_focus.link);
    wl_list_remove(&input->primary.link);
    wl_list_remove(&input->request_drag.link);
    wl_list_remove(&input->start_drag.link);
}
