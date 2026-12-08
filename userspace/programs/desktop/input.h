// Wayland backend devices feed the desktop seat. The scene picks a surface and
// wlroots preserves the pointer grab across motion and button releases.
struct Keyboard {
    struct Desktop *desktop;
    struct wlr_keyboard *device;
    struct wl_listener key, modifiers, destroy;
};

static void keyboard_key(struct wl_listener *listener, void *data) {
    struct Keyboard *keyboard = wl_container_of(listener, keyboard, key);
    struct wlr_keyboard_key_event *key = data;
    wlr_seat_set_keyboard(keyboard->desktop->seat, keyboard->device);
    wlr_seat_keyboard_notify_key(keyboard->desktop->seat, key->time_msec, key->keycode, key->state);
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

static void update_pointer(struct Desktop *desktop, uint32_t time) {
    double x, y;
    struct wlr_scene_node *node = pointer_node(desktop, &x, &y);
    struct wlr_scene_surface *surface = node && node->type == WLR_SCENE_NODE_BUFFER ?
        wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node)) : NULL;
    struct wlr_surface *target = surface ? surface->surface : NULL;
    if (desktop->seat->pointer_state.focused_surface != target &&
        !wlr_seat_pointer_has_grab(desktop->seat))
        show_shape(desktop, "left_ptr");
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

static void pointer_button(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, button);
    struct wlr_pointer_button_event *event = data;
    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED && !desktop->seat->pointer_state.button_count) {
        update_pointer(desktop, event->time_msec);
        double x, y;
        for (struct wlr_scene_node *node = pointer_node(desktop, &x, &y); node;
             node = node->parent ? &node->parent->node : NULL) {
            if (node->data) {
                focus_view(desktop, node->data);
                break;
            }
        }
    }
    wlr_seat_pointer_notify_button(desktop->seat, event->time_msec, event->button, event->state);
}

static void pointer_axis(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, axis);
    struct wlr_pointer_axis_event *event = data;
    wlr_seat_pointer_notify_axis(desktop->seat, event->time_msec, event->orientation, event->delta,
                                event->delta_discrete, event->source, event->relative_direction);
}

static void pointer_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, pointer_frame);
    wlr_seat_pointer_notify_frame(desktop->seat);
}

static bool cursor_allowed(struct Desktop *desktop, struct wlr_seat_client *client, uint32_t serial) {
    return client == desktop->seat->pointer_state.focused_client &&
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
