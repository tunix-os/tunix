// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/types/wlr_pointer_constraints_v1.h>

void request_selection(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.selection);
    struct wlr_seat_request_set_selection_event* event = data;
    struct wlr_seat* seat = desktop->input.seat;
    if (seat->keyboard_state.focused_client &&
        wlr_seat_client_validate_event_serial(seat->keyboard_state.focused_client, event->serial))
        wlr_seat_set_selection(seat, event->source, event->serial);
}

// Wayland backend devices feed the desktop seat. The scene picks a surface and
// wlroots preserves the pointer grab across motion and button releases.
enum { PRIMARY_BUTTON = 0x110 }; // evdev BTN_LEFT

// Associate a press with the actual seat recipient. Neither a client
// timestamp nor an unrelated window commit can request an earlier frame.
static void expect_feedback(struct Desktop* desktop, struct wlr_surface* recipient) {
    struct View* view = desktop->input.focus;
    if (view && recipient && wlr_surface_get_root_surface(recipient) == view->surface)
        view->feedback_ns = clock_sample(CLOCK_MONOTONIC);
}

struct Keyboard {
    struct Desktop* desktop;
    struct wlr_keyboard* device;
    struct wl_listener key, modifiers, destroy;
    // One entry per concurrently held key in this wlroots keyboard.
    uint32_t consumed[WLR_KEYBOARD_KEYS_CAP];
    size_t count;
};

static void keyboard_key(struct wl_listener* listener, void* data) {
    struct Keyboard* keyboard = wl_container_of(listener, keyboard, key);
    struct wlr_keyboard_key_event* key = data;
    struct Desktop* desktop = keyboard->desktop;
    const bool pressed = key->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    wlr_seat_set_keyboard(desktop->input.seat, keyboard->device);
    for (size_t i = 0; i < keyboard->count; ++i) {
        if (keyboard->consumed[i] == key->keycode) {
            if (!pressed)
                keyboard->consumed[i] = keyboard->consumed[--keyboard->count];
            return;
        }
    }
    if (!idle_activity(desktop))
        return;
    if (pressed) {
        // A shortcut can synchronously enter another surface. Exclude its
        // key from that enter as well as from the matching release.
        if (keyboard->count == WLR_KEYBOARD_KEYS_CAP)
            return;
        keyboard->consumed[keyboard->count++] = key->keycode;
        if (handle_shortcut(desktop, keyboard->device, key->keycode))
            return;
        --keyboard->count;
    }
    if (desktop->launcher && desktop->trace_launcher && pressed)
        trace_launcher(desktop, 'K');
    if (desktop->launcher && pending_launcher_key(desktop, keyboard->device, key))
        return;
    if (desktop->probe.rows && pressed && key->keycode == 30)
        probe_key(desktop, key->time_msec);
    if (desktop->key_forwards && pressed && desktop->key_count < desktop->key_capacity) {
        const char* id = desktop->input.focus ? view_app_id(desktop->input.focus) : NULL;
        if (id && (!strcmp(id, "org.tunix.KeyLatency") || !strcmp(id, "org.tunix.GameLatency") ||
                   !strncmp(id, "org.tunix.W9.gui-", sizeof("org.tunix.W9.gui-") - 1))) {
            desktop->key_forwards[desktop->key_count++] = (struct KeyForward){
                .ns = probe_clock(),
                .received = native_input_received(desktop->native),
                .code = key->keycode,
                .frame_start = desktop->last_frame_start,
                .frame_end = desktop->last_frame_end,
                .frame_cpu = desktop->last_frame_cpu,
                .timing = desktop->last_frame_timing,
            };
            if (desktop->key_flush)
                desktop->key_flush_client =
                    wl_resource_get_client(desktop->input.focus->surface->resource);
        }
    }
    if (pressed)
        expect_feedback(desktop, desktop->input.seat->keyboard_state.focused_surface);
    wlr_seat_keyboard_notify_key(desktop->input.seat, key->time_msec, key->keycode, key->state);
}

void enter_keyboard(struct Desktop* desktop, struct wlr_surface* surface, bool grabbed_popup) {
    struct wlr_seat* seat = desktop->input.seat;
    struct wlr_keyboard* device = wlr_seat_get_keyboard(seat);
    struct Keyboard* keyboard = device->data;
    uint32_t held[WLR_KEYBOARD_KEYS_CAP];
    size_t count = 0;
    for (size_t i = 0; i < device->num_keycodes; ++i) {
        size_t j = 0;
        while (j < keyboard->count && keyboard->consumed[j] != device->keycodes[i])
            ++j;
        if (j == keyboard->count)
            held[count++] = device->keycodes[i];
    }
    // The XDG grab ignores ordinary focus changes. Only the compositor's
    // selected popup may enter directly, with the same key filtering.
    if (grabbed_popup)
        wlr_seat_keyboard_enter(seat, surface, held, count, &device->modifiers);
    else
        wlr_seat_keyboard_notify_enter(seat, surface, held, count, &device->modifiers);
}

static void keyboard_modifiers(struct wl_listener* listener, void* data) {
    (void)data;
    struct Keyboard* keyboard = wl_container_of(listener, keyboard, modifiers);
    if (keyboard->desktop->idle.parked || keyboard->desktop->idle.locking)
        return;
    wlr_seat_set_keyboard(keyboard->desktop->input.seat, keyboard->device);
    const uint32_t held = keyboard->desktop->input.cycle_modifiers;
    if ((wlr_keyboard_get_modifiers(keyboard->device) & held) != held)
        finish_cycle(keyboard->desktop);
    wlr_seat_keyboard_notify_modifiers(keyboard->desktop->input.seat, &keyboard->device->modifiers);
}

static void keyboard_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct Keyboard* keyboard = wl_container_of(listener, keyboard, destroy);
    if (keyboard->desktop->running &&
        keyboard->device == wlr_seat_get_keyboard(keyboard->desktop->input.seat))
        finish_cycle(keyboard->desktop);
    keyboard->device->data = NULL;
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->destroy.link);
    free(keyboard);
}

struct Pointer {
    struct wlr_pointer* device;
    double last_x, last_y;
    bool sampled;
    struct wl_list link;
    struct wl_listener destroy;
};

static void pointer_destroy(struct wl_listener* listener, void* data) {
    (void)data;
    struct Pointer* pointer = wl_container_of(listener, pointer, destroy);
    wl_list_remove(&pointer->link);
    wl_list_remove(&pointer->destroy.link);
    free(pointer);
}

// wlroots applies rotation to absolute devices mapped to a physical output.
// On one screen that mapping is unambiguous. With several screens an
// unassociated seat tablet instead spans the logical desktop. A nested
// pointer is always relative to its named parent window.
void map_pointers(struct Desktop* desktop) {
    struct Pointer* pointer;
    wl_list_for_each(pointer, &desktop->pointers, link) {
        pointer->sampled = false;
        const char* name = pointer->device->output_name;
        struct wlr_output* target = NULL;
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            if (!output->wlr || (name && strcmp(name, output->wlr->name)))
                continue;
            if (target) {
                target = NULL;
                break;
            }
            target = output->wlr;
        }
        wlr_cursor_map_input_to_output(desktop->input.cursor, &pointer->device->base, target);
    }
}

static void new_input(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.added);
    struct wlr_input_device* input = data;
    if (input->type == WLR_INPUT_DEVICE_POINTER) {
        struct wlr_pointer* device = wlr_pointer_from_input_device(input);
        {
            struct Pointer* pointer = calloc(1, sizeof(*pointer));
            if (!pointer)
                return;
            pointer->device = device;
            wl_list_insert(&desktop->pointers, &pointer->link);
            subscribe(&input->events.destroy, &pointer->destroy, pointer_destroy);
        }

        wlr_cursor_attach_input_device(desktop->input.cursor, input);
        map_pointers(desktop);
        wlr_seat_set_capabilities(desktop->input.seat,
                                  desktop->input.seat->capabilities | WL_SEAT_CAPABILITY_POINTER);
        return;
    }
    if (input->type != WLR_INPUT_DEVICE_KEYBOARD)
        return;

    struct Keyboard* keyboard = calloc(1, sizeof(*keyboard));
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    struct xkb_keymap* keymap = context ? xkb_keymap_new_from_names(context, NULL, 0) : NULL;
    struct wlr_keyboard* device = wlr_keyboard_from_input_device(input);
    const bool ready = keyboard && keymap && wlr_keyboard_set_keymap(device, keymap);
    if (keymap)
        xkb_keymap_unref(keymap);
    if (context)
        xkb_context_unref(context);
    if (!ready) {
        free(keyboard);
        return;
    }
    keyboard->desktop = desktop;
    keyboard->device = device;
    device->data = keyboard;
    wlr_keyboard_set_repeat_info(device, 30, 400);
    subscribe(&device->events.key, &keyboard->key, keyboard_key);
    subscribe(&device->events.modifiers, &keyboard->modifiers, keyboard_modifiers);
    subscribe(&input->events.destroy, &keyboard->destroy, keyboard_destroy);
    wlr_seat_set_keyboard(desktop->input.seat, device);
    wlr_seat_set_capabilities(desktop->input.seat,
                              desktop->input.seat->capabilities | WL_SEAT_CAPABILITY_KEYBOARD);
    if (desktop->input.focus)
        focus_view(desktop, desktop->input.focus);
}

static void show_shape(struct Desktop* desktop, const char* name) {
    if (!name || !wlr_xcursor_manager_get_xcursor(desktop->input.theme, name, 1))
        name = "left_ptr";
    wlr_cursor_set_xcursor(desktop->input.cursor, desktop->input.theme, name);
}

static struct wlr_scene_node* pointer_node(struct Desktop* desktop, double* x, double* y) {
    // Only output trees can be drop targets. The icon follows the pointer
    // above them and must never obscure the destination's input region.
    double lx = desktop->input.cursor->x, ly = desktop->input.cursor->y;
    struct wlr_output* wlr = wlr_output_layout_output_at(desktop->layout, lx, ly);
    struct Output* output = wlr ? wlr->data : NULL;
    return output ? wlr_scene_node_at(&output->root->node, lx, ly, x, y) : NULL;
}

static struct View* hit_view(struct wlr_scene_node* node) {
    for (; node; node = node->parent ? &node->parent->node : NULL)
        if (node->type == WLR_SCENE_NODE_TREE && node->data)
            return node->data;
    return NULL;
}

static struct wlr_surface* hit_surface(struct wlr_scene_node* node) {
    if (!node || node->type != WLR_SCENE_NODE_BUFFER)
        return NULL;
    struct wlr_scene_surface* surface =
        wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node));
    return surface ? surface->surface : NULL;
}

static uint32_t frame_edges(struct View* view, double x, double y) {
    const int border = view->desktop->decor_theme.border;
    uint32_t edges = 0;
    if (x < border)
        edges |= WLR_EDGE_LEFT;
    else if (x >= view->back->width - border)
        edges |= WLR_EDGE_RIGHT;
    if (y < border)
        edges |= WLR_EDGE_TOP;
    else if (y >= view->back->height - border)
        edges |= WLR_EDGE_BOTTOM;
    return edges;
}

void begin_grab(struct View* view, uint32_t edges) {
    struct Desktop* desktop = view->desktop;
    if (view->background || view->minimized || (view->maximized && edges) || view->space->full ||
        desktop->input.grab || desktop->input.seat->drag)
        return;
    desktop->input.split_resize = edges && resize_split(view, edges, false);
    if (view->tiled && edges && !desktop->input.split_resize)
        return;
    desktop->input.grab = view;
    desktop->input.grab_x = desktop->input.cursor->x;
    desktop->input.grab_y = desktop->input.cursor->y;
    desktop->input.grab_box = view->box;
    refresh_constraints(desktop);
    const struct wlr_box geometry = view_geometry(view);
    if (framed(view) && view->back) {
        desktop->input.grab_box.width = view->back->width;
        desktop->input.grab_box.height = view->back->height;
    } else if (geometry.width > 0 && geometry.height > 0) {
        desktop->input.grab_box.width = geometry.width;
        desktop->input.grab_box.height = geometry.height;
    }
    desktop->input.grab_edges = edges;
    if (edges && view->toplevel)
        wlr_xdg_toplevel_set_resizing(view->toplevel, true);
    show_shape(desktop, edges ? wlr_xcursor_get_resize_name(edges) : "grabbing");
}

void end_grab(struct Desktop* desktop) {
    if (desktop->input.grab && desktop->input.grab->toplevel && desktop->input.grab_edges)
        wlr_xdg_toplevel_set_resizing(desktop->input.grab->toplevel, false);
    if (desktop->input.grab)
        schedule_spaces(desktop);
    desktop->input.grab = NULL;
    desktop->input.preview_zone = NULL;
    if (desktop->input.preview) {
        wlr_scene_node_destroy(&desktop->input.preview->node);
        desktop->input.preview = NULL;
    }
}

static void finish_grab(struct Desktop* desktop) {
    struct View* view = desktop->input.grab;
    const char* zone = desktop->input.preview_zone;
    end_grab(desktop);
    if (view && zone)
        snap(view, zone);
}

static void grab_motion(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    struct View* view = input->grab;
    struct wlr_box start = input->grab_box;
    struct wlr_box box = start;
    const int dx = (int)(desktop->input.cursor->x - desktop->input.grab_x);
    const int dy = (int)(desktop->input.cursor->y - desktop->input.grab_y);
    const uint32_t edges = desktop->input.grab_edges;
    if (input->split_resize) {
        if (!resize_split(view, edges, true))
            end_grab(desktop);
        return;
    }
    if (!dx && !dy)
        return;
    if (view->tiled) {
        view->floating_override = true;
        view->floating = view->box;
        reflow(view->space);
    }
    if ((view->maximized || view->zone.width) && !edges) {
        // Restore under the pointer after motion, keeping double clicks
        // and the initial button-down free of geometry changes.
        struct wlr_box old = view->box;
        view->zone = (struct wlr_box){0};
        if (view->maximized) {
            view->maximized = false;
            notify_maximized(view);
            publish_task(view);
        }
        start = view->floating;
        double x = input->grab_x - view_output(view)->root->node.x;
        start.x = x - (x - old.x) * start.width / (old.width ?: 1);
        start.y = old.y;
        view->floating = box = input->grab_box = start;
        layout_view(view, true);
    }
    if (!edges) {
        struct wlr_output* wlr =
            wlr_output_layout_output_at(desktop->layout, input->cursor->x, input->cursor->y);
        struct Output *from = view_output(view), *to = wlr ? wlr->data : NULL;
        if (to && to != from && !to->active->full && !parent_view(view)) {
            // Rebase once in the destination's coordinates, preserving
            // the pointer offset. Ordinary workspace moves cancel grabs.
            input->grab = NULL;
            move_to_space(view, to->active, true);
            input->grab = view;
            start.x = clamp_axis((int64_t)start.x + from->root->node.x - to->root->node.x, INT_MIN,
                                 INT_MAX);
            start.y = clamp_axis((int64_t)start.y + from->root->node.y - to->root->node.y, INT_MIN,
                                 INT_MAX);
            input->grab_box = start;
        }
        update_preview(view);
        // Use the rebased origin on the crossing event itself. layout_view
        // applies the same work-area constraints as a keyboard move.
        box.x = clamp_axis((int64_t)start.x + dx, INT_MIN, INT_MAX);
        box.y = clamp_axis((int64_t)start.y + dy, INT_MIN, INT_MAX);
    } else {
        view->zone = (struct wlr_box){0};
        struct SizeHints limits = size_hints(view);
        int min_width = limits.min_w, min_height = limits.min_h;
        int max_width = limits.max_w, max_height = limits.max_h;
        if (edges & WLR_EDGE_LEFT) {
            box.width = clamp_axis((int64_t)start.width - dx, min_width, max_width);
            box.x = clamp_axis((int64_t)start.x + start.width - box.width, INT_MIN, INT_MAX);
        } else if (edges & WLR_EDGE_RIGHT) {
            box.width = clamp_axis((int64_t)start.width + dx, min_width, max_width);
        }
        if (edges & WLR_EDGE_TOP) {
            box.height = clamp_axis((int64_t)start.height - dy, min_height, max_height);
            box.y = clamp_axis((int64_t)start.y + start.height - box.height, INT_MIN, INT_MAX);
        } else if (edges & WLR_EDGE_BOTTOM) {
            box.height = clamp_axis((int64_t)start.height + dy, min_height, max_height);
        }
    }
    view->floating = box;
    layout_view(view, edges != 0);
}

// A new window can cover a stationary cursor. Re-evaluate the target after
// scene commits settle, once per event-loop turn. Otherwise scroll and cursor
// shape requests keep going to the previous window until a physical motion.
static void repick(void* opaque) {
    struct Desktop* desktop = opaque;
    struct Input* input = &desktop->input;
    input->repick = NULL;
    if (desktop->idle.parked || desktop->idle.blanked || desktop->idle.locking || desktop->prompt ||
        desktop->region || desktop->overview || input->grab || input->grab_button ||
        input->seat->pointer_state.button_count || input->constraint ||
        wlr_seat_pointer_has_grab(input->seat))
        return;
    update_pointer(desktop, probe_clock() / 1000000);
    wlr_seat_pointer_notify_frame(input->seat);
}

void repick_pointer(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    if (desktop->running && !input->repick)
        input->repick =
            wl_event_loop_add_idle(wl_display_get_event_loop(desktop->display), repick, desktop);
}

void update_pointer(struct Desktop* desktop, uint32_t time) {
    const double dx = desktop->input.cursor->x - desktop->input.pointer_x;
    const double dy = desktop->input.cursor->y - desktop->input.pointer_y;
    desktop->input.pointer_x = desktop->input.cursor->x;
    desktop->input.pointer_y = desktop->input.cursor->y;
    if (desktop->overview) {
        overview_motion(desktop);
        return;
    }
    if (desktop->region) {
        move_region(desktop);
        return;
    }
    if (desktop->prompt)
        return;
    if (desktop->input.drag_tree)
        wlr_scene_node_set_position(&desktop->input.drag_tree->node, desktop->input.pointer_x,
                                    desktop->input.pointer_y);
    if (desktop->input.grab) {
        grab_motion(desktop);
        return;
    }
    if (desktop->input.grab_button)
        return;

    // Preserve the default Wayland implicit grab until the last release.
    // wlroots implements explicit grabs separately, such as popup grabs.
    const struct wlr_seat_pointer_state* pointer = &desktop->input.seat->pointer_state;
    const bool explicit_grab = wlr_seat_pointer_has_grab(desktop->input.seat);
    if (!explicit_grab && pointer->button_count && pointer->focused_surface) {
        // Keep X's implicit grab. Only a hit on a normal client can become
        // a cross-protocol destination, never a protected desktop surface.
        if (desktop->xwayland && wlr_xwayland_drag_active(desktop->xwayland)) {
            double sx = 0, sy = 0;
            struct wlr_scene_node* node = pointer_node(desktop, &sx, &sy);
            struct wlr_surface* target = hit_view(node) ? hit_surface(node) : NULL;
            wlr_xwayland_drag_motion(desktop->xwayland, target, time, sx, sy);
        }
        wlr_seat_pointer_notify_motion(desktop->input.seat, time, pointer->sx + dx,
                                       pointer->sy + dy);
        return;
    }
    double x, y;
    struct wlr_scene_node* node = pointer_node(desktop, &x, &y);
    struct wlr_surface* target = hit_surface(node);
    if (!explicit_grab) {
        struct View* view = hit_view(node);
        if (!target && view && framed(view) && view->back) {
            const uint32_t edges =
                view->maximized
                    ? 0
                    : frame_edges(
                          view,
                          desktop->input.cursor->x - view_output(view)->root->node.x - view->box.x,
                          desktop->input.cursor->y - view_output(view)->root->node.y - view->box.y);
            show_shape(desktop, edges ? wlr_xcursor_get_resize_name(edges) : "left_ptr");
        } else if (desktop->input.seat->pointer_state.focused_surface != target) {
            show_shape(desktop, "left_ptr");
        }
    }
    if (target) {
        wlr_seat_pointer_notify_enter(desktop->input.seat, target, x, y);
        wlr_seat_pointer_notify_motion(desktop->input.seat, time, x, y);
    } else {
        wlr_seat_pointer_notify_clear_focus(desktop->input.seat);
    }
}

static void pointer_motion(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.motion);
    if (!idle_activity(desktop))
        return;
    struct wlr_pointer_motion_event* event = data;
    move_pointer(desktop, &event->pointer->base, event->time_msec, event->delta_x, event->delta_y,
                 event->unaccel_dx, event->unaccel_dy);
}

static void pointer_absolute(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.absolute);
    if (!idle_activity(desktop))
        return;
    struct wlr_pointer_motion_absolute_event* event = data;
    double x, y;
    wlr_cursor_absolute_to_layout_coords(desktop->input.cursor, &event->pointer->base, event->x,
                                         event->y, &x, &y);
    double dx = x - desktop->input.cursor->x, dy = y - desktop->input.cursor->y;
    // A locked cursor stays put. Absolute devices still measure displacement
    // between consecutive samples rather than from the original lock point.
    struct Pointer* pointer;
    wl_list_for_each(pointer, &desktop->pointers, link) {
        if (pointer->device != event->pointer)
            continue;
        if (pointer->sampled && desktop->input.constraint &&
            desktop->input.constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
            dx = x - pointer->last_x;
            dy = y - pointer->last_y;
        }
        pointer->last_x = x;
        pointer->last_y = y;
        pointer->sampled = true;
        break;
    }
    move_pointer(desktop, &event->pointer->base, event->time_msec, dx, dy, dx, dy);
}

static bool click_frame(struct View* view, struct wlr_scene_node* node, uint32_t time) {
    if (!framed(view) || !view->chrome)
        return false;
    bool chrome = false;
    for (; node; node = node->parent ? &node->parent->node : NULL)
        if (node == &view->chrome->node)
            chrome = true;
    if (!chrome)
        return false;

    struct Desktop* desktop = view->desktop;
    const double x = desktop->input.cursor->x - view_output(view)->root->node.x - view->box.x;
    const double y = desktop->input.cursor->y - view_output(view)->root->node.y - view->box.y;
    const struct DecorationTheme* theme = &desktop->decor_theme;
    if (y >= theme->border && y < theme->border + theme->title_height &&
        x >= button_left(theme, view->back->width, 0) && x < view->back->width - theme->border) {
        const int button = (x - button_left(theme, view->back->width, 0)) / theme->title_height;
        switch (theme->buttons[button]) {
        case CLOSE:
            close_view(view);
            break;
        case MAXIMIZE:
            set_maximized(view, !view->maximized);
            break;
        case MINIMIZE:
            set_minimized(view, true);
            break;
        default:
            break;
        }
    } else {
        struct Input* input = &desktop->input;
        uint32_t edges = frame_edges(view, x, y);
        if (!edges && input->last_title == view && time - input->title_time <= 350 &&
            abs(input->title_x - (int)x) <= 4 && abs(input->title_y - (int)y) <= 4) {
            input->last_title = NULL;
            set_maximized(view, !view->maximized);
        } else {
            input->last_title = edges ? NULL : view;
            input->title_time = time;
            input->title_x = x;
            input->title_y = y;
            begin_grab(view, edges);
        }
    }
    return true;
}

static void pointer_button(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.button);
    if (!idle_activity(desktop))
        return;
    struct wlr_pointer_button_event* event = data;
    if (desktop->overview) {
        const bool press = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
        if (event->button == PRIMARY_BUTTON)
            overview_click(desktop, press);
        else if (!press)
            close_overview(desktop);
        if (press && !desktop->overview)
            desktop->input.grab_button = event->button;
        return;
    }
    if (desktop->region) {
        if (event->button != PRIMARY_BUTTON ||
            !select_region(desktop, event->state == WL_POINTER_BUTTON_STATE_PRESSED))
            cancel_region(desktop);
        return;
    }
    if (desktop->prompt) {
        if (event->button == PRIMARY_BUTTON)
            prompt_button(desktop, event->state == WL_POINTER_BUTTON_STATE_PRESSED);
        return;
    }
    bool consumed = desktop->input.grab_button != 0;
    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !consumed &&
        !desktop->input.seat->pointer_state.button_count && !desktop->input.grab &&
        !wlr_seat_pointer_has_grab(desktop->input.seat)) {
        update_pointer(desktop, event->time_msec);
        double x, y;
        struct wlr_scene_node* node = pointer_node(desktop, &x, &y);
        if (desktop->launcher) {
            struct Panel* target = launcher_focus(desktop);
            if (!target ||
                desktop->input.seat->pointer_state.focused_surface != target->surface->surface) {
                // An outside click dismisses the chooser. Do not click
                // through to an action in the newly exposed window.
                desktop->input.grab_button = event->button;
                close_launcher(desktop);
                return;
            }
        }
        struct View* view = hit_view(node);
        if (view) {
            focus_view(desktop, view);
            if (view != desktop->input.focus ||
                (event->button == PRIMARY_BUTTON && click_frame(view, node, event->time_msec))) {
                desktop->input.grab_button = event->button;
                consumed = true;
            }
        } else {
            focus_panel_at(desktop, node);
        }
    }
    if (!consumed && desktop->xwayland && event->state == WL_POINTER_BUTTON_STATE_RELEASED)
        wlr_xwayland_drag_release(desktop->xwayland, event->button);
    // For guest-local latency joins, timestamp the actual forwarding point.
    // The VNC/host clock and the compositor's relative log clock differ.
    const uint64_t dispatch = desktop->probe.rows && !consumed ? probe_clock() : 0;
    if (!consumed && event->state == WL_POINTER_BUTTON_STATE_PRESSED)
        expect_feedback(desktop, desktop->input.seat->pointer_state.focused_surface);
    if (!consumed)
        wlr_seat_pointer_notify_button(desktop->input.seat, event->time_msec, event->button,
                                       event->state);
    wlr_log(WLR_DEBUG, "Pointer button %u %s (client=%d compositor=%d) dispatch_ns=%llu",
            event->button, event->state == WL_POINTER_BUTTON_STATE_PRESSED ? "pressed" : "released",
            desktop->input.seat->pointer_state.focused_client != NULL, consumed,
            (unsigned long long)dispatch);
    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED &&
        desktop->input.grab_button == event->button) {
        finish_grab(desktop);
        desktop->input.grab_button = 0;
    }
    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED && !desktop->input.grab_button &&
        !desktop->input.seat->pointer_state.button_count) {
        finish_grab(desktop);
        update_pointer(desktop, event->time_msec);
    }
}

static void pointer_axis(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.axis);
    if (!idle_activity(desktop))
        return;
    struct wlr_pointer_axis_event* event = data;
    if (desktop->overview) {
        if (event->delta)
            overview_scroll(desktop, event->delta < 0);
        return;
    }
    if (desktop->region || desktop->prompt || desktop->input.grab || desktop->input.grab_button)
        return;
    wlr_seat_pointer_notify_axis(desktop->input.seat, event->time_msec, event->orientation,
                                 event->delta, event->delta_discrete, event->source,
                                 event->relative_direction);
}

static void pointer_frame(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, input.pointer_frame);
    wlr_seat_pointer_notify_frame(desktop->input.seat);
}

static bool cursor_allowed(struct Desktop* desktop, struct wlr_seat_client* client,
                           uint32_t serial) {
    return !desktop->input.grab && !desktop->input.grab_button &&
           client == desktop->input.seat->pointer_state.focused_client &&
           wlr_seat_client_validate_event_serial(client, serial);
}

static void request_cursor(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event* event = data;
    if (cursor_allowed(desktop, event->seat_client, event->serial))
        wlr_cursor_set_surface(desktop->input.cursor, event->surface, event->hotspot_x,
                               event->hotspot_y);
}

static void request_shape(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, input.set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event* event = data;
    if (event->device_type == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER &&
        cursor_allowed(desktop, event->seat_client, event->serial))
        show_shape(desktop, wlr_cursor_shape_v1_name(event->shape));
}

static struct wlr_xcursor_manager* cursor_theme(struct Desktop* desktop) {
    const char* theme = getenv("XCURSOR_THEME");
    const char* size = getenv("XCURSOR_SIZE");
    char* end;
    unsigned long pixels = size ? strtoul(size, &end, 10) : 24;
    if (!pixels || pixels > INT_MAX || (size && *end))
        pixels = 24;
    if (*desktop->appearance.cursor_theme)
        theme = desktop->appearance.cursor_theme;
    return wlr_xcursor_manager_create(theme && *theme ? theme : "Vimix-cursors", pixels);
}

bool refresh_cursor_theme(struct Desktop* desktop) {
    struct wlr_xcursor_manager* next = cursor_theme(desktop);
    if (!next || !wlr_xcursor_manager_load(next, 1)) {
        if (next)
            wlr_xcursor_manager_destroy(next);
        return false;
    }
    struct wlr_xcursor_manager* prior = desktop->input.theme;
    desktop->input.theme = next;
    show_shape(desktop, "default");
    if (*desktop->appearance.cursor_theme)
        setenv("XCURSOR_THEME", desktop->appearance.cursor_theme, 1);
    wlr_xcursor_manager_destroy(prior);
    return true;
}

bool start_input(struct Desktop* desktop, struct wlr_backend* backend,
                 struct wlr_output_layout* layout) {
    desktop->input.seat = wlr_seat_create(desktop->display, "seat0");
    desktop->input.cursor = wlr_cursor_create();
    desktop->input.theme = cursor_theme(desktop);
    struct wlr_cursor_shape_manager_v1* shapes =
        wlr_cursor_shape_manager_v1_create(desktop->display, 1);
    if (!desktop->input.seat || !desktop->input.cursor || !desktop->input.theme || !shapes ||
        !wlr_xcursor_manager_load(desktop->input.theme, 1))
        return false;
    wlr_cursor_attach_output_layout(desktop->input.cursor, layout);
    show_shape(desktop, "left_ptr");
    subscribe(&backend->events.new_input, &desktop->input.added, new_input);
    subscribe(&desktop->input.cursor->events.motion, &desktop->input.motion, pointer_motion);
    subscribe(&desktop->input.cursor->events.motion_absolute, &desktop->input.absolute,
              pointer_absolute);
    subscribe(&desktop->input.cursor->events.button, &desktop->input.button, pointer_button);
    subscribe(&desktop->input.cursor->events.axis, &desktop->input.axis, pointer_axis);
    subscribe(&desktop->input.cursor->events.frame, &desktop->input.pointer_frame, pointer_frame);
    subscribe(&desktop->input.seat->events.request_set_cursor, &desktop->input.set_cursor,
              request_cursor);
    subscribe(&shapes->events.request_set_shape, &desktop->input.set_shape, request_shape);
    return start_protocols(desktop) && load_shortcuts(desktop);
}

void stop_input(struct Desktop* desktop) {
    if (!desktop->input.added.notify)
        return;
    if (desktop->input.repick)
        wl_event_source_remove(desktop->input.repick);
    stop_protocols(desktop);
    wl_list_remove(&desktop->input.added.link);
    wl_list_remove(&desktop->input.motion.link);
    wl_list_remove(&desktop->input.absolute.link);
    wl_list_remove(&desktop->input.button.link);
    wl_list_remove(&desktop->input.axis.link);
    wl_list_remove(&desktop->input.pointer_frame.link);
    wl_list_remove(&desktop->input.set_cursor.link);
    wl_list_remove(&desktop->input.set_shape.link);
}
