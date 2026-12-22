// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

static void hover(void* data, struct wl_pointer* pointer, uint32_t serial,
                  struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y) {
    (void)pointer;
    (void)serial;
    (void)surface;
    (void)x;
    (void)y;
    ((struct Probe*)data)->hover = true;
}

static void leave(void* data, struct wl_pointer* pointer, uint32_t serial,
                  struct wl_surface* surface) {
    (void)pointer;
    (void)serial;
    (void)surface;
    ((struct Probe*)data)->left = true;
}

static void motion(void* data, struct wl_pointer* pointer, uint32_t time, wl_fixed_t x,
                   wl_fixed_t y) {
    (void)pointer;
    (void)time;
    (void)x;
    (void)y;
    CHECK(!((struct Probe*)data)->locked);
}

static void press(void* data, struct wl_pointer* pointer, uint32_t serial, uint32_t time,
                  uint32_t button, uint32_t state) {
    (void)pointer;
    (void)time;
    (void)button;
    if (state)
        ((struct Probe*)data)->button = serial;
}

static void frame(void* data, struct wl_pointer* pointer) {
    (void)pointer;
    (void)data;
}

static void locked(void* data, struct zwp_locked_pointer_v1* lock) {
    (void)lock;
    ((struct Probe*)data)->locked = true;
}

static void moved(void* data, struct zwp_relative_pointer_v1* pointer, uint32_t hi, uint32_t lo,
                  wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t raw_x, wl_fixed_t raw_y) {
    (void)pointer;
    (void)hi;
    (void)lo;
    (void)dy;
    (void)raw_x;
    (void)raw_y;
    if (dx)
        ((struct Probe*)data)->motion = true;
}

static void send_data(void* data, struct wl_data_source* source, const char* mime, int fd) {
    (void)data;
    (void)source;
    CHECK(!strcmp(mime, "text/plain") && write(fd, "abc", 3) == 3);
    close(fd);
}

static void offer(void* data, struct wl_data_device* device, struct wl_data_offer* offer) {
    (void)data;
    (void)device;
    (void)offer;
}

static void selection(void* data, struct wl_data_device* device, struct wl_data_offer* offer) {
    (void)device;
    ((struct Probe*)data)->selection = offer;
}

static void drag_enter(void* data, struct wl_data_device* device, uint32_t serial,
                       struct wl_surface* surface, wl_fixed_t x, wl_fixed_t y,
                       struct wl_data_offer* item) {
    (void)device;
    (void)x;
    (void)y;
    struct Probe* probe = data;
    CHECK(item && surface == probe->surface);
    probe->destination = item;
    wl_data_offer_accept(item, serial, "text/plain");
}

static void drag_drop(void* data, struct wl_data_device* device) {
    (void)device;
    ((struct Probe*)data)->dropped = true;
}

static void drag_leave(void* data, struct wl_data_device* device) {
    (void)data;
    (void)device;
}

static void drag_motion(void* data, struct wl_data_device* device, uint32_t time, wl_fixed_t x,
                        wl_fixed_t y) {
    (void)data;
    (void)device;
    (void)time;
    (void)x;
    (void)y;
}

static void drag_mime(void* data, struct wl_data_source* source, const char* mime) {
    (void)data;
    (void)source;
    (void)mime;
}

static void read_offer(struct Probe* probe, struct wl_data_offer* from) {
    int pipefd[2];
    CHECK(!pipe(pipefd));
    wl_data_offer_receive(from, "text/plain", pipefd[1]);
    close(pipefd[1]);
    CHECK(wl_display_roundtrip(probe->display) >= 0);
    char bytes[3];
    CHECK(read(pipefd[0], bytes, 3) == 3 && !memcmp(bytes, "abc", 3));
    close(pipefd[0]);
}

static void verify_drag(struct Probe* probe) {
    CHECK(probe->constraints && probe->clipboard && probe->relative);
    struct wl_pointer* pointer = wl_seat_get_pointer(probe->seat);
    static const struct wl_pointer_listener events = {
        .enter = hover,
        .leave = leave,
        .button = press,
        .motion = motion,
        .frame = frame,
    };
    CHECK(!wl_pointer_add_listener(pointer, &events, probe));
    request_pointer("hover");
    while (!probe->hover)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    struct zwp_locked_pointer_v1* lock =
        zwp_pointer_constraints_v1_lock_pointer(probe->constraints, probe->surface, pointer, NULL,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    struct zwp_relative_pointer_v1* relative =
        zwp_relative_pointer_manager_v1_get_relative_pointer(probe->relative, pointer);
    static const struct zwp_locked_pointer_v1_listener lock_events = {.locked = locked};
    static const struct zwp_relative_pointer_v1_listener motion_events = {moved};
    CHECK(!zwp_locked_pointer_v1_add_listener(lock, &lock_events, probe));
    CHECK(!zwp_relative_pointer_v1_add_listener(relative, &motion_events, probe));
    CHECK(wl_display_roundtrip(probe->display) >= 0 && probe->locked);
    request_pointer("relative");
    while (!probe->motion)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    zwp_locked_pointer_v1_destroy(lock);
    probe->locked = false;

    struct wl_data_device* device =
        wl_data_device_manager_get_data_device(probe->clipboard, probe->seat);
    static const struct wl_data_device_listener clipboard = {
        .data_offer = offer,
        .selection = selection,
        .enter = drag_enter,
        .leave = drag_leave,
        .motion = drag_motion,
        .drop = drag_drop,
    };
    static const struct wl_data_source_listener source_events = {.target = drag_mime,
                                                                 .send = send_data};
    CHECK(!wl_data_device_add_listener(device, &clipboard, probe));
    struct wl_data_source* source = wl_data_device_manager_create_data_source(probe->clipboard);
    CHECK(!wl_data_source_add_listener(source, &source_events, probe));
    wl_data_source_offer(source, "text/plain");
    wl_data_device_set_selection(device, source, probe->serial);
    CHECK(wl_display_roundtrip(probe->display) >= 0 && probe->selection);
    read_offer(probe, probe->selection);

    // Complete a real v1 drop, including MIME acceptance and a transfer
    // after pointer release, before testing withdrawal during a second drag.
    request_pointer("drag-begin");
    while (!probe->button)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    struct wl_data_source* accepted = wl_data_device_manager_create_data_source(probe->clipboard);
    CHECK(!wl_data_source_add_listener(accepted, &source_events, probe));
    wl_data_source_offer(accepted, "text/plain");
    wl_data_device_start_drag(device, accepted, probe->surface, NULL, probe->button);
    CHECK(wl_display_roundtrip(probe->display) >= 0 && probe->left);
    request_pointer("drag-enter");
    while (!probe->destination)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    CHECK(wl_display_roundtrip(probe->display) >= 0);
    request_pointer("drag-end");
    while (!probe->dropped)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    read_offer(probe, probe->destination);
    wl_data_offer_destroy(probe->destination);
    wl_data_source_destroy(accepted);
    probe->left = false;
    probe->button = 0;

    request_pointer("press");
    while (!probe->button)
        CHECK(wl_display_dispatch(probe->display) >= 0);
    struct wl_data_source* drag = wl_data_device_manager_create_data_source(probe->clipboard);
    wl_data_source_offer(drag, "text/plain");
    wl_data_device_start_drag(device, drag, probe->surface, NULL, probe->button);
    CHECK(wl_display_roundtrip(probe->display) >= 0 && probe->left);
    // Caller disconnects while the drag is active, before the button goes up.
}
