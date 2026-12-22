// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

struct SeatEvents {
    struct wl_seat* seat;
    struct wl_pointer* pointer;
    struct wl_keyboard* keyboard;
    struct xkb_state* keys;
    struct wl_surface* keyboard_focus;
    int repeat, delay, last_motion_x;
    unsigned key_presses, key_releases, clicks, scrolls, capabilities;
    xkb_keysym_t last_symbol;
#ifdef LATENCY_PROBE
    void (*observe_key)(void*, uint32_t, uint32_t);
    void* key_context;
#endif
};

static void received_keymap(void* opaque, struct wl_keyboard* kbd, uint32_t format, int fd,
                            uint32_t size) {
    (void)kbd;
    struct SeatEvents* events = opaque;
    CHECK(format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 1);
    /* Version 5 permits shared read-only mapping of the sealed backing. */
    char* data = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(data != MAP_FAILED && data[size - 1] == 0);
    close(fd);
    struct xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    CHECK(ctx);
    struct xkb_keymap* map = xkb_keymap_new_from_string(ctx, data, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                        XKB_KEYMAP_COMPILE_NO_FLAGS);
    CHECK(map);
    xkb_state_unref(events->keys);
    events->keys = xkb_state_new(map);
    CHECK(events->keys && xkb_keymap_key_repeats(map, 30 + 8));
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
    CHECK(!munmap(data, size));
}

static void entered(void* opaque, struct wl_keyboard* kbd, uint32_t serial,
                    struct wl_surface* surface, struct wl_array* keys) {
    (void)kbd;
    (void)serial;
    (void)keys;
    struct SeatEvents* events = opaque;
    CHECK(events->keys && !events->keyboard_focus);
    events->keyboard_focus = surface;
}

static void left(void* opaque, struct wl_keyboard* kbd, uint32_t serial,
                 struct wl_surface* surface) {
    (void)kbd;
    (void)serial;
    struct SeatEvents* events = opaque;
    CHECK(events->keyboard_focus == surface);
    events->keyboard_focus = NULL;
}

static void received_key(void* opaque, struct wl_keyboard* kbd, uint32_t serial, uint32_t time,
                         uint32_t key, uint32_t state) {
    (void)kbd;
    (void)serial;
    (void)time;
    struct SeatEvents* events = opaque;
#ifdef LATENCY_PROBE
    if (events->observe_key)
        events->observe_key(events->key_context, key, state);
#endif
    CHECK(events->keyboard_focus);
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        events->last_symbol = xkb_state_key_get_one_sym(events->keys, key + 8);
        ++events->key_presses;
    } else {
        ++events->key_releases;
    }
}

static void modifiers(void* opaque, struct wl_keyboard* kbd, uint32_t serial, uint32_t down,
                      uint32_t latched, uint32_t locked, uint32_t group) {
    (void)kbd;
    (void)serial;
    struct SeatEvents* events = opaque;
    xkb_state_update_mask(events->keys, down, latched, locked, 0, 0, group);
}

static void repeat_info(void* opaque, struct wl_keyboard* kbd, int32_t rate, int32_t delay) {
    (void)kbd;
    struct SeatEvents* events = opaque;
    events->repeat = rate;
    events->delay = delay;
}

static const struct wl_keyboard_listener keyboard_events = {
    received_keymap, entered, left, received_key, modifiers, repeat_info};

static void pointer_entered(void* opaque, struct wl_pointer* pointer, uint32_t serial,
                            struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
    (void)opaque;
    (void)pointer;
    (void)serial;
    (void)surface;
    (void)x;
    (void)y;
}

static void pointer_left(void* opaque, struct wl_pointer* pointer, uint32_t serial,
                         struct wl_surface* surface) {
    (void)opaque;
    (void)pointer;
    (void)serial;
    (void)surface;
}

static void pointer_moved(void* opaque, struct wl_pointer* pointer, uint32_t time, wl_fixed_t x,
                          wl_fixed_t y) {
    (void)pointer;
    (void)time;
    (void)y;
    ((struct SeatEvents*)opaque)->last_motion_x = wl_fixed_to_int(x);
}

static void pointer_button(void* opaque, struct wl_pointer* pointer, uint32_t serial, uint32_t time,
                           uint32_t button, uint32_t state) {
    (void)pointer;
    (void)serial;
    (void)time;
    (void)state;
    CHECK(button == 0x110);
    ++((struct SeatEvents*)opaque)->clicks;
}

static void pointer_axis(void* opaque, struct wl_pointer* pointer, uint32_t time, uint32_t axis,
                         wl_fixed_t value) {
    (void)pointer;
    (void)time;
    CHECK(axis == WL_POINTER_AXIS_VERTICAL_SCROLL && value > 0);
    ++((struct SeatEvents*)opaque)->scrolls;
}

static void pointer_frame(void* opaque, struct wl_pointer* pointer) {
    (void)opaque;
    (void)pointer;
}

static void pointer_axis_source(void* opaque, struct wl_pointer* pointer, uint32_t source) {
    (void)opaque;
    (void)pointer;
    CHECK(source == WL_POINTER_AXIS_SOURCE_WHEEL);
}

static void pointer_axis_step(void* opaque, struct wl_pointer* pointer, uint32_t axis,
                              int32_t steps) {
    (void)opaque;
    (void)pointer;
    (void)axis;
    CHECK(steps == 1);
}

static const struct wl_pointer_listener pointer_events = {
    .enter = pointer_entered,
    .leave = pointer_left,
    .motion = pointer_moved,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_discrete = pointer_axis_step,
};

static void seat_capabilities(void* opaque, struct wl_seat* seat, uint32_t capabilities) {
    struct SeatEvents* events = opaque;
    events->capabilities = capabilities;
    if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && events->keyboard) {
        wl_keyboard_release(events->keyboard);
        events->keyboard = NULL;
    }
    if (!(capabilities & WL_SEAT_CAPABILITY_POINTER) && events->pointer) {
        wl_pointer_release(events->pointer);
        events->pointer = NULL;
    }
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !events->keyboard) {
        events->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(events->keyboard, &keyboard_events, events);
    }
    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !events->pointer) {
        events->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(events->pointer, &pointer_events, events);
    }
}

static void seat_name(void* opaque, struct wl_seat* seat, const char* name) {
    (void)opaque;
    (void)seat;
#ifdef LATENCY_PROBE
    (void)name;
#else
    CHECK(!strcmp(name, "seat0"));
#endif
}

static const struct wl_seat_listener seat_events = {seat_capabilities, seat_name};

static void bind_seat_events(struct SeatEvents* events, struct wl_registry* registry, uint32_t id) {
    events->seat = wl_registry_bind(registry, id, &wl_seat_interface, 5);
    wl_seat_add_listener(events->seat, &seat_events, events);
}

static void release_seat_events(struct SeatEvents* events) {
    if (events->pointer)
        wl_pointer_release(events->pointer);
    if (events->keyboard)
        wl_keyboard_release(events->keyboard);
    if (events->seat)
        wl_seat_release(events->seat);
    xkb_state_unref(events->keys);
}
