// Wayland backend devices feed the desktop seat. The scene picks a surface and
// wlroots preserves the pointer grab across motion and button releases.
enum { PRIMARY_BUTTON = 0x110 }; // evdev BTN_LEFT

struct Keyboard {
    struct Desktop *desktop;
    struct wlr_keyboard *device;
    struct wl_listener key, modifiers, destroy;
};

static void keyboard_key(struct wl_listener *listener, void *data) {
    struct Keyboard *keyboard = wl_container_of(listener, keyboard, key);
    struct wlr_keyboard_key_event *key = data;
    struct Desktop *desktop = keyboard->desktop;
    const bool pressed = key->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    enum { KEY_ESC = 1, KEY_BACKSPACE = 14 };
    const uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->device) &
        (WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO);
    if (desktop->native && pressed && key->keycode == KEY_BACKSPACE &&
        modifiers == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT)) {
        wl_display_terminate(desktop->display);
        return;
    }
    if (key->keycode == KEY_ESC &&
        (desktop->terminal_shortcut || (pressed && modifiers == WLR_MODIFIER_LOGO))) {
        if (pressed && !desktop->terminal_shortcut)
            toggle_terminal(desktop);
        desktop->terminal_shortcut = pressed;
        return;
    }
    wlr_seat_set_keyboard(desktop->seat, keyboard->device);
    if (desktop->probe.rows && pressed && key->keycode == 30)
        probe_key(desktop, key->time_msec);
    if (desktop->key_forwards && pressed && desktop->key_count < desktop->key_capacity) {
        const char *id = desktop->focus ? desktop->focus->toplevel->app_id : NULL;
        if (id && (!strcmp(id, "org.tunix.KeyLatency") || !strcmp(id, "org.tunix.GameLatency") ||
                   !strncmp(id, "org.tunix.W9.gui-", sizeof("org.tunix.W9.gui-") - 1))) {
            desktop->key_forwards[desktop->key_count++] = (struct KeyForward){
                .ns = probe_clock(), .received = native_input_received(desktop->native), .code = key->keycode,
                .frame_start = desktop->last_frame_start, .frame_end = desktop->last_frame_end,
                .frame_cpu = desktop->last_frame_cpu, .timing = desktop->last_frame_timing,
            };
            if (desktop->key_flush)
                desktop->key_flush_client = wl_resource_get_client(desktop->focus->toplevel->resource);
        }
    }
    wlr_seat_keyboard_notify_key(desktop->seat, key->time_msec, key->keycode, key->state);
}

static void keyboard_modifiers(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
    wlr_seat_set_keyboard(keyboard->desktop->seat, keyboard->device);
    wlr_seat_keyboard_notify_modifiers(keyboard->desktop->seat, &keyboard->device->modifiers);
}

static void keyboard_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->destroy.link);
    free(keyboard);
}

static void new_input(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, input);
    struct wlr_input_device *input = data;
    if (input->type == WLR_INPUT_DEVICE_POINTER) {
        wlr_cursor_attach_input_device(desktop->cursor, input);
        wlr_seat_set_capabilities(desktop->seat, desktop->seat->capabilities | WL_SEAT_CAPABILITY_POINTER);
        return;
    }
    if (input->type != WLR_INPUT_DEVICE_KEYBOARD)
        return;

    struct Keyboard *keyboard = calloc(1, sizeof(*keyboard));
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    struct xkb_keymap *keymap = context ? xkb_keymap_new_from_names(context, NULL, 0) : NULL;
    struct wlr_keyboard *device = wlr_keyboard_from_input_device(input);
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
    wlr_keyboard_set_repeat_info(device, 30, 400);
    subscribe(&device->events.key, &keyboard->key, keyboard_key);
    subscribe(&device->events.modifiers, &keyboard->modifiers, keyboard_modifiers);
    subscribe(&input->events.destroy, &keyboard->destroy, keyboard_destroy);
    wlr_seat_set_keyboard(desktop->seat, device);
    wlr_seat_set_capabilities(desktop->seat, desktop->seat->capabilities | WL_SEAT_CAPABILITY_KEYBOARD);
    if (desktop->focus)
        focus_view(desktop, desktop->focus);
}

static void show_shape(struct Desktop *desktop, const char *name) {
    if (!name || !wlr_xcursor_manager_get_xcursor(desktop->theme, name, 1))
        name = "left_ptr";
    wlr_cursor_set_xcursor(desktop->cursor, desktop->theme, name);
}

static struct wlr_scene_node *pointer_node(struct Desktop *desktop, double *x, double *y) {
    return wlr_scene_node_at(&desktop->scene->tree.node, desktop->cursor->x, desktop->cursor->y, x, y);
}

static struct View *hit_view(struct wlr_scene_node *node) {
    for (; node; node = node->parent ? &node->parent->node : NULL)
        if (node->type == WLR_SCENE_NODE_TREE && node->data)
            return node->data;
    return NULL;
}

static uint32_t frame_edges(struct View *view, double x, double y) {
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

static void begin_grab(struct View *view, uint32_t edges) {
    struct Desktop *desktop = view->desktop;
    if (view->background || view->minimized || view->maximized || desktop->full || desktop->grab)
        return;
    desktop->grab = view;
    desktop->grab_x = desktop->cursor->x;
    desktop->grab_y = desktop->cursor->y;
    desktop->grab_box = view->floating;
    const struct wlr_box geometry = view->toplevel->base->geometry;
    if (framed(view) && view->back) {
        desktop->grab_box.width = view->back->width;
        desktop->grab_box.height = view->back->height;
    } else if (geometry.width > 0 && geometry.height > 0) {
        desktop->grab_box.width = geometry.width;
        desktop->grab_box.height = geometry.height;
    }
    desktop->grab_edges = edges;
    if (edges)
        wlr_xdg_toplevel_set_resizing(view->toplevel, true);
    show_shape(desktop, edges ? wlr_xcursor_get_resize_name(edges) : "grabbing");
}

static void end_grab(struct Desktop *desktop) {
    if (desktop->grab && desktop->grab_edges)
        wlr_xdg_toplevel_set_resizing(desktop->grab->toplevel, false);
    desktop->grab = NULL;
}

static int clamp_axis(int64_t value, int minimum, int maximum) {
    return value < minimum ? minimum : value > maximum ? maximum : value;
}

static void grab_motion(struct Desktop *desktop) {
    struct View *view = desktop->grab;
    const struct wlr_box start = desktop->grab_box;
    struct wlr_box box = start;
    const int dx = (int)(desktop->cursor->x - desktop->grab_x);
    const int dy = (int)(desktop->cursor->y - desktop->grab_y);
    const uint32_t edges = desktop->grab_edges;
    if (!edges) {
        const struct wlr_box work = desktop->usable;
        const int visible = framed(view) ? desktop->decor_theme.title_height : 1;
        box.x = clamp_axis((int64_t)box.x + dx, work.x, work.x + (work.width > visible ? work.width - visible : 0));
        box.y = clamp_axis((int64_t)box.y + dy, work.y, work.y + (work.height > visible ? work.height - visible : 0));
    } else {
        const int border = framed(view) ? desktop->decor_theme.border : 0;
        const int title = framed(view) ? desktop->decor_theme.title_height : 0;
        const int extra_width = 2 * border, extra_height = 2 * border + title;
        const struct wlr_xdg_toplevel_state *client = &view->toplevel->current;
        const int min_width = clamp_axis((int64_t)client->min_width + extra_width, 1 + extra_width, INT_MAX);
        const int min_height = clamp_axis((int64_t)client->min_height + extra_height, 1 + extra_height, INT_MAX);
        const int max_width = client->max_width ?
            clamp_axis((int64_t)client->max_width + extra_width, min_width, INT_MAX) : INT_MAX;
        const int max_height = client->max_height ?
            clamp_axis((int64_t)client->max_height + extra_height, min_height, INT_MAX) : INT_MAX;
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

static void update_pointer(struct Desktop *desktop, uint32_t time) {
    const double dx = desktop->cursor->x - desktop->pointer_x;
    const double dy = desktop->cursor->y - desktop->pointer_y;
    desktop->pointer_x = desktop->cursor->x;
    desktop->pointer_y = desktop->cursor->y;
    if (desktop->grab) {
        grab_motion(desktop);
        return;
    }
    if (desktop->grab_button)
        return;

    // Preserve the default Wayland implicit grab until the last release.
    // wlroots implements explicit grabs separately, such as popup grabs.
    const struct wlr_seat_pointer_state *pointer = &desktop->seat->pointer_state;
    const bool explicit_grab = wlr_seat_pointer_has_grab(desktop->seat);
    if (!explicit_grab && pointer->button_count && pointer->focused_surface) {
        wlr_seat_pointer_notify_motion(desktop->seat, time, pointer->sx + dx, pointer->sy + dy);
        return;
    }
    double x, y;
    struct wlr_scene_node *node = pointer_node(desktop, &x, &y);
    struct wlr_scene_surface *surface = node && node->type == WLR_SCENE_NODE_BUFFER ?
        wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node)) : NULL;
    struct wlr_surface *target = surface ? surface->surface : NULL;
    if (!explicit_grab) {
        struct View *view = hit_view(node);
        if (!target && view && framed(view) && view->back) {
            const uint32_t edges = view->maximized ? 0 : frame_edges(view, desktop->cursor->x - view->box.x,
                                                                       desktop->cursor->y - view->box.y);
            show_shape(desktop, edges ? wlr_xcursor_get_resize_name(edges) : "left_ptr");
        } else if (desktop->seat->pointer_state.focused_surface != target) {
            show_shape(desktop, "left_ptr");
        }
    }
    if (target) {
        wlr_seat_pointer_notify_enter(desktop->seat, target, x, y);
        wlr_seat_pointer_notify_motion(desktop->seat, time, x, y);
    } else {
        wlr_seat_pointer_notify_clear_focus(desktop->seat);
    }
}

static void pointer_motion(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, motion);
    struct wlr_pointer_motion_event *event = data;
    wlr_cursor_move(desktop->cursor, &event->pointer->base, event->delta_x, event->delta_y);
    update_pointer(desktop, event->time_msec);
}

static void pointer_absolute(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, absolute);
    struct wlr_pointer_motion_absolute_event *event = data;
    wlr_cursor_warp_absolute(desktop->cursor, &event->pointer->base, event->x, event->y);
    update_pointer(desktop, event->time_msec);
}

static bool click_frame(struct View *view, struct wlr_scene_node *node) {
    if (!framed(view) || !view->chrome)
        return false;
    bool chrome = false;
    for (; node; node = node->parent ? &node->parent->node : NULL)
        if (node == &view->chrome->node)
            chrome = true;
    if (!chrome)
        return false;

    struct Desktop *desktop = view->desktop;
    const double x = desktop->cursor->x - view->box.x;
    const double y = desktop->cursor->y - view->box.y;
    const struct DecorationTheme *theme = &desktop->decor_theme;
    if (y >= theme->border && y < theme->border + theme->title_height &&
        x >= button_left(theme, view->back->width, 0) && x < view->back->width - theme->border) {
        const int button = (x - button_left(theme, view->back->width, 0)) / theme->title_height;
        switch (theme->buttons[button]) {
        case CLOSE: wlr_xdg_toplevel_send_close(view->toplevel); break;
        case MAXIMIZE: set_maximized(view, !view->maximized); break;
        case MINIMIZE: set_minimized(view, true); break;
        default: break;
        }
    } else {
        begin_grab(view, frame_edges(view, x, y));
    }
    return true;
}

static void pointer_button(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, button);
    struct wlr_pointer_button_event *event = data;
    bool consumed = desktop->grab_button != 0;
    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !consumed &&
        !desktop->seat->pointer_state.button_count && !desktop->grab && !wlr_seat_pointer_has_grab(desktop->seat)) {
        update_pointer(desktop, event->time_msec);
        double x, y;
        struct wlr_scene_node *node = pointer_node(desktop, &x, &y);
        struct View *view = hit_view(node);
        if (view) {
            focus_view(desktop, view);
            if (event->button == PRIMARY_BUTTON && click_frame(view, node)) {
                desktop->grab_button = event->button;
                consumed = true;
            }
        }
    }
    if (!consumed)
        wlr_seat_pointer_notify_button(desktop->seat, event->time_msec, event->button, event->state);
    wlr_log(WLR_DEBUG, "Pointer button %u %s (client=%d compositor=%d)", event->button,
            event->state == WL_POINTER_BUTTON_STATE_PRESSED ? "pressed" : "released",
            desktop->seat->pointer_state.focused_client != NULL, consumed);
    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED &&
        desktop->grab_button == event->button) {
        end_grab(desktop);
        desktop->grab_button = 0;
    }
    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED &&
        !desktop->grab_button && !desktop->seat->pointer_state.button_count) {
        end_grab(desktop);
        update_pointer(desktop, event->time_msec);
    }
}

static void pointer_axis(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, axis);
    struct wlr_pointer_axis_event *event = data;
    if (desktop->grab || desktop->grab_button)
        return;
    wlr_seat_pointer_notify_axis(desktop->seat, event->time_msec, event->orientation, event->delta,
                                event->delta_discrete, event->source, event->relative_direction);
}

static void pointer_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, pointer_frame);
    wlr_seat_pointer_notify_frame(desktop->seat);
}

static bool cursor_allowed(struct Desktop *desktop, struct wlr_seat_client *client, uint32_t serial) {
    return !desktop->grab && !desktop->grab_button && client == desktop->seat->pointer_state.focused_client &&
           wlr_seat_client_validate_event_serial(client, serial);
}

static void request_cursor(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;
    if (cursor_allowed(desktop, event->seat_client, event->serial))
        wlr_cursor_set_surface(desktop->cursor, event->surface, event->hotspot_x, event->hotspot_y);
}

static void request_shape(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
    if (event->device_type == WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER &&
        cursor_allowed(desktop, event->seat_client, event->serial))
        show_shape(desktop, wlr_cursor_shape_v1_name(event->shape));
}

static bool start_input(struct Desktop *desktop, struct wlr_backend *backend,
                        struct wlr_output_layout *layout) {
    const char *theme = getenv("XCURSOR_THEME");
    const char *size = getenv("XCURSOR_SIZE");
    char *end;
    unsigned long pixels = size ? strtoul(size, &end, 10) : 24;
    if (!pixels || pixels > INT_MAX || (size && *end))
        pixels = 24;
    desktop->seat = wlr_seat_create(desktop->display, "seat0");
    desktop->cursor = wlr_cursor_create();
    desktop->theme = wlr_xcursor_manager_create(theme && *theme ? theme : "Vimix-cursors", pixels);
    struct wlr_cursor_shape_manager_v1 *shapes = wlr_cursor_shape_manager_v1_create(desktop->display, 1);
    if (!desktop->seat || !desktop->cursor || !desktop->theme || !shapes ||
        !wlr_xcursor_manager_load(desktop->theme, 1))
        return false;
    wlr_cursor_attach_output_layout(desktop->cursor, layout);
    show_shape(desktop, "left_ptr");
    subscribe(&backend->events.new_input, &desktop->input, new_input);
    subscribe(&desktop->cursor->events.motion, &desktop->motion, pointer_motion);
    subscribe(&desktop->cursor->events.motion_absolute, &desktop->absolute, pointer_absolute);
    subscribe(&desktop->cursor->events.button, &desktop->button, pointer_button);
    subscribe(&desktop->cursor->events.axis, &desktop->axis, pointer_axis);
    subscribe(&desktop->cursor->events.frame, &desktop->pointer_frame, pointer_frame);
    subscribe(&desktop->seat->events.request_set_cursor, &desktop->set_cursor, request_cursor);
    subscribe(&shapes->events.request_set_shape, &desktop->set_shape, request_shape);
    return true;
}

static void stop_input(struct Desktop *desktop) {
    if (!desktop->input.notify)
        return;
    wl_list_remove(&desktop->input.link);
    wl_list_remove(&desktop->motion.link);
    wl_list_remove(&desktop->absolute.link);
    wl_list_remove(&desktop->button.link);
    wl_list_remove(&desktop->axis.link);
    wl_list_remove(&desktop->pointer_frame.link);
    wl_list_remove(&desktop->set_cursor.link);
    wl_list_remove(&desktop->set_shape.link);
}
