#include "latency_trace.h"
#include "seat.h"
#include "scene.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <tunix/ipc.h>
#include <tunix/seat.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>

enum { SEAT_VERSION = 5, BUTTON_FIRST = 0x110, BUTTON_COUNT = 8 };
enum { KEYCODE_OFFSET = 8 };

struct Seat {
    struct Scene *scene;
    struct wl_global *global;
    struct wl_event_source *source;
    struct wl_list devices, keyboards, pointers;
    struct wl_resource *keyboard, *pointer;
    struct xkb_state *keys;
    unsigned char *pressed;
    size_t key_count;
    uint32_t keymap_size, modifiers[4];
    uint32_t pointer_serial;
    unsigned buttons;
    int fd, keymap_fd, x, y;
    bool active, pointer_hidden;
};

static bool focus_matches(struct wl_resource *device, struct wl_resource *surface) {
    return surface && wl_resource_get_user_data(device) &&
           wl_resource_get_client(device) == wl_resource_get_client(surface);
}

static void pointer_frame(struct wl_resource *pointer) {
    if (wl_resource_get_version(pointer) >= WL_POINTER_FRAME_SINCE_VERSION)
        wl_pointer_send_frame(pointer);
}

static wl_fixed_t coordinate(int64_t value) {
    const int64_t fixed = value * 256;
    return fixed > INT32_MAX ? INT32_MAX : fixed < INT32_MIN ? INT32_MIN : (wl_fixed_t)fixed;
}

static void relative_position(const struct Seat *seat, wl_fixed_t *x, wl_fixed_t *y) {
    int sx, sy;
    scene_surface_position(seat->pointer, &sx, &sy);
    *x = coordinate(seat->x - (int64_t)sx);
    *y = coordinate(seat->y - (int64_t)sy);
}

static void pointer_enter(struct Seat *seat, struct wl_resource *device, uint32_t serial) {
    wl_fixed_t x, y;
    relative_position(seat, &x, &y);
    wl_pointer_send_enter(device, serial, seat->pointer, x, y);
    pointer_frame(device);
}

static void pointer_focus(struct Seat *seat, struct wl_resource *surface) {
    if (surface == seat->pointer)
        return;
    uint32_t serial = wl_display_next_serial(seat->scene->display);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->pointers) {
        if (focus_matches(device, seat->pointer)) {
            wl_pointer_send_leave(device, serial, seat->pointer);
            pointer_frame(device);
        }
    }
    seat->pointer = surface;
    seat->pointer_serial = surface ? serial : 0;
    if (seat->pointer_hidden) {
        seat->pointer_hidden = false;
        scene_cursor(seat->scene, seat->x, seat->y, true);
    }
    if (surface) {
        wl_resource_for_each(device, &seat->pointers)
            if (focus_matches(device, surface))
                pointer_enter(seat, device, serial);
    }
}

static void send_modifiers(struct Seat *seat, struct wl_resource *device, uint32_t serial) {
    const uint32_t *m = seat->modifiers;
    wl_keyboard_send_modifiers(device, serial, m[0], m[1], m[2], m[3]);
}

static bool keyboard_enter(struct Seat *seat, struct wl_resource *device, uint32_t serial) {
    struct wl_array pressed;
    wl_array_init(&pressed);
    for (size_t i = 0; i < seat->key_count; ++i) {
        if (!seat->pressed[i])
            continue;
        uint32_t *key = wl_array_add(&pressed, sizeof(*key));
        if (!key) {
            wl_array_release(&pressed);
            wl_resource_post_no_memory(device);
            return false;
        }
        *key = i;
    }
    wl_keyboard_send_enter(device, serial, seat->keyboard, &pressed);
    wl_array_release(&pressed);
    send_modifiers(seat, device, serial);
    return true;
}

static void keyboard_focus(struct Seat *seat, struct wl_resource *surface) {
    if (surface == seat->keyboard)
        return;
    uint32_t serial = wl_display_next_serial(seat->scene->display);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->keyboards)
        if (focus_matches(device, seat->keyboard))
            wl_keyboard_send_leave(device, serial, seat->keyboard);
    scene_activate(seat->keyboard, surface);
    seat->keyboard = surface;
    if (surface) {
        wl_resource_for_each(device, &seat->keyboards)
            if (focus_matches(device, surface))
                keyboard_enter(seat, device, serial);
    }
}

static void key(struct Seat *seat, uint32_t time, unsigned code, bool down) {
    if (code >= seat->key_count || seat->pressed[code] == down)
        return;
#ifdef TUNIX_FRAME_TRACE
    if (down) {
        ++probe.sequence;
        probe.input_ms = time;
        PROBE_STAMP(dispatch);
    }
#endif
    // Physical-session logout stays in the compositor event loop. Clients
    // cannot synthesize events on the receive-only seat descriptor.
    if (down && code == 14 /* evdev KEY_BACKSPACE */ &&
        xkb_state_mod_name_is_active(seat->keys, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_DEPRESSED) > 0 &&
        xkb_state_mod_name_is_active(seat->keys, XKB_MOD_NAME_ALT, XKB_STATE_MODS_DEPRESSED) > 0) {
        wl_display_terminate(seat->scene->display);
        return;
    }
    seat->pressed[code] = down;
    xkb_state_update_key(seat->keys, code + KEYCODE_OFFSET, down ? XKB_KEY_DOWN : XKB_KEY_UP);
    const uint32_t next[] = {
        xkb_state_serialize_mods(seat->keys, XKB_STATE_MODS_DEPRESSED),
        xkb_state_serialize_mods(seat->keys, XKB_STATE_MODS_LATCHED),
        xkb_state_serialize_mods(seat->keys, XKB_STATE_MODS_LOCKED),
        xkb_state_serialize_layout(seat->keys, XKB_STATE_LAYOUT_EFFECTIVE),
    };
    bool changed = memcmp(next, seat->modifiers, sizeof(next)) != 0;
    memcpy(seat->modifiers, next, sizeof(next));
    uint32_t serial = wl_display_next_serial(seat->scene->display);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->keyboards) {
        if (!focus_matches(device, seat->keyboard))
            continue;
        wl_keyboard_send_key(device, serial, time, code, down ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                               : WL_KEYBOARD_KEY_STATE_RELEASED);
        if (changed)
            send_modifiers(seat, device, serial);
    }
}

static void button(struct Seat *seat, uint32_t time, unsigned code, bool down) {
    if (code < BUTTON_FIRST || code - BUTTON_FIRST >= BUTTON_COUNT)
        return;
    const unsigned bit = 1u << (code - BUTTON_FIRST);
    if (!!(seat->buttons & bit) == down)
        return;
    if (down && !seat->buttons && seat->pointer) {
        if (!scene_raise(seat->pointer))
            return;
        keyboard_focus(seat, seat->pointer);
    }
    seat->buttons ^= bit;
    uint32_t serial = wl_display_next_serial(seat->scene->display);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->pointers) {
        if (!focus_matches(device, seat->pointer))
            continue;
        wl_pointer_send_button(device, serial, time, code, down ? WL_POINTER_BUTTON_STATE_PRESSED
                                                                 : WL_POINTER_BUTTON_STATE_RELEASED);
        pointer_frame(device);
    }
    if (!seat->buttons)
        seat_scene_changed(seat);
}

static int position(int previous, int32_t delta, unsigned limit) {
    int64_t absolute = previous + (int64_t)delta;
    return absolute < 0 ? 0 : absolute >= limit ? (int)limit - 1 : (int)absolute;
}

static int absolute_position(int previous, int32_t value, unsigned limit) {
    if (value < 0 || !limit)
        return previous;
    return (int)((uint64_t)value * (limit - 1) / INT32_MAX);
}

static void motion(struct Seat *seat, const struct tunix_seat_event *event) {
    const bool absolute = event->kind == TU_SEAT_MOTION_ABSOLUTE;
    if (absolute && (event->a < -1 || event->b < -1))
        return;
    const unsigned width = seat->scene->output->width, height = seat->scene->output->height;
    seat->x = absolute ? absolute_position(seat->x, event->a, width) : position(seat->x, event->a, width);
    seat->y = absolute ? absolute_position(seat->y, event->b, height) : position(seat->y, event->b, height);
    scene_cursor(seat->scene, seat->x, seat->y, !seat->pointer_hidden);
    seat_scene_changed(seat);
    if (!seat->pointer)
        return;
    wl_fixed_t x, y;
    relative_position(seat, &x, &y);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->pointers) {
        if (focus_matches(device, seat->pointer)) {
            wl_pointer_send_motion(device, event->time, x, y);
            pointer_frame(device);
        }
    }
}

static void scroll_axis(struct wl_resource *device, uint32_t time, unsigned axis, int steps) {
    if (!steps)
        return;
    /* Clamp this packet's conversion to signed 24.8 Wayland coordinates. */
    steps = steps > 4096 ? 4096 : steps < -4096 ? -4096 : steps;
    if (wl_resource_get_version(device) >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION)
        wl_pointer_send_axis_discrete(device, axis, steps);
    wl_pointer_send_axis(device, time, axis, wl_fixed_from_int(15 * steps));
}

static void scroll(struct Seat *seat, const struct tunix_seat_event *event) {
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->pointers) {
        if (!focus_matches(device, seat->pointer))
            continue;
        if (wl_resource_get_version(device) >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION)
            wl_pointer_send_axis_source(device, WL_POINTER_AXIS_SOURCE_WHEEL);
        scroll_axis(device, event->time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, event->a);
        scroll_axis(device, event->time, WL_POINTER_AXIS_VERTICAL_SCROLL, event->b);
        pointer_frame(device);
    }
}

static void cancel(struct Seat *seat, uint32_t time) {
    /* Cross-session handoff clears keys and buttons before leaving focus.
     * We never import a previous session's physically held key set. */
    for (size_t i = 0; i < seat->key_count; ++i)
        if (seat->pressed[i])
            key(seat, time, i, false);
    for (unsigned i = 0; i < BUTTON_COUNT; ++i)
        if (seat->buttons & (1u << i))
            button(seat, time, BUTTON_FIRST + i, false);
    keyboard_focus(seat, NULL);
    pointer_focus(seat, NULL);
    scene_cursor(seat->scene, seat->x, seat->y, false);
}

static void capabilities(struct Seat *seat) {
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->devices)
        wl_seat_send_capabilities(device, seat->active ? WL_SEAT_CAPABILITY_KEYBOARD |
                                                          WL_SEAT_CAPABILITY_POINTER : 0);
}

static void consume(struct Seat *seat, const struct tunix_seat_event *event) {
    switch (event->kind) {
    case TU_SEAT_RESET:
        cancel(seat, event->time);
        seat_scene_changed(seat);
        break;
    case TU_SEAT_KEY:
        if (event->b == 0 || event->b == 1)
            key(seat, event->time, event->a, event->b);
        break;
    case TU_SEAT_MOTION:
    case TU_SEAT_MOTION_ABSOLUTE:
        motion(seat, event);
        break;
    case TU_SEAT_BUTTON:
        if (event->b == 0 || event->b == 1)
            button(seat, event->time, event->a, event->b);
        break;
    case TU_SEAT_SCROLL:
        if (event->a || event->b)
            scroll(seat, event);
        break;
    }
}

static int dispatch(int fd, uint32_t mask, void *data) {
    struct Seat *seat = data;
    /* Yield to client work when the producer is faster than this dispatch. */
    for (unsigned i = 0; i < 64; ++i) {
        struct tunix_seat_event events[TU_SEAT_PACKET_EVENTS];
        ssize_t bytes = recv(fd, events, sizeof(events), MSG_DONTWAIT | MSG_TRUNC);
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes < 0 && errno == EAGAIN && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
            return 0;
        if (bytes <= 0 || (size_t)bytes > sizeof(events) || (size_t)bytes % sizeof(events[0])) {
            seat_detach(seat);
            return 0;
        }
        for (size_t n = 0; n < (size_t)bytes / sizeof(events[0]); ++n)
            consume(seat, &events[n]);
    }
    return 0;
}

static void release(struct wl_client *client, struct wl_resource *object) {
    (void)client;
    wl_resource_destroy(object);
}

static void remove_device(struct wl_resource *object) {
    wl_list_remove(wl_resource_get_link(object));
}

static void set_cursor(struct wl_client *client, struct wl_resource *device, uint32_t serial,
                       struct wl_resource *surface, int32_t x, int32_t y) {
    (void)client;
    (void)x;
    (void)y;
    struct Seat *seat = wl_resource_get_user_data(device);
    if (!seat || !focus_matches(device, seat->pointer) || seat->pointer_serial != serial)
        return;
    // A nested compositor can draw its own pointer in its output buffer.
    // The legacy compositor uses its fallback when asked for a visible image.
    if (seat->pointer_hidden != (surface == NULL)) {
        seat->pointer_hidden = surface == NULL;
        scene_cursor(seat->scene, seat->x, seat->y, !seat->pointer_hidden);
    }
}

static const struct wl_pointer_interface pointer_api = {
    .set_cursor = set_cursor,
    .release = release
};
static const struct wl_keyboard_interface keyboard_api = {.release = release};

static void new_pointer(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    struct Seat *seat = wl_resource_get_user_data(resource);
    struct wl_resource *device = wl_resource_create(client, &wl_pointer_interface,
                                                    wl_resource_get_version(resource), id);
    if (!device) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(&seat->pointers, wl_resource_get_link(device));
    wl_resource_set_implementation(device, &pointer_api, seat->active ? seat : NULL, remove_device);
    if (focus_matches(device, seat->pointer))
        pointer_enter(seat, device, seat->pointer_serial);
}

static void new_keyboard(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    struct Seat *seat = wl_resource_get_user_data(resource);
    struct wl_resource *device = wl_resource_create(client, &wl_keyboard_interface,
                                                    wl_resource_get_version(resource), id);
    if (!device) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(&seat->keyboards, wl_resource_get_link(device));
    wl_resource_set_implementation(device, &keyboard_api, seat->active ? seat : NULL, remove_device);
    if (!seat->active)
        return;
    wl_keyboard_send_keymap(device, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, seat->keymap_fd, seat->keymap_size);
    if (wl_resource_get_version(device) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
        wl_keyboard_send_repeat_info(device, 30, 400);
    if (focus_matches(device, seat->keyboard))
        keyboard_enter(seat, device, wl_display_next_serial(seat->scene->display));
}

static void new_touch(struct wl_client *client, struct wl_resource *resource, uint32_t id) {
    (void)client;
    (void)id;
    wl_resource_post_error(resource, WL_SEAT_ERROR_MISSING_CAPABILITY, "seat has no touch device");
}

static const struct wl_seat_interface seat_api = {
    .get_pointer = new_pointer, .get_keyboard = new_keyboard, .get_touch = new_touch,
    .release = release,
};

static void bind_seat(struct wl_client *client, void *opaque, uint32_t version, uint32_t id) {
    struct Seat *seat = opaque;
    struct wl_resource *device = wl_resource_create(client, &wl_seat_interface, version, id);
    if (!device) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_list_insert(&seat->devices, wl_resource_get_link(device));
    wl_resource_set_implementation(device, &seat_api, seat, remove_device);
    if (version >= WL_SEAT_NAME_SINCE_VERSION)
        wl_seat_send_name(device, "seat0");
    wl_seat_send_capabilities(device, seat->active ? WL_SEAT_CAPABILITY_KEYBOARD |
                                                      WL_SEAT_CAPABILITY_POINTER : 0);
}

static int keymap_file(const char *mapping, uint32_t *size) {
    const size_t length = strlen(mapping) + 1;
    if (length > UINT32_MAX || length > SIZE_MAX - 4095)
        return -1;
    const size_t extent = (length + 4095) & ~(size_t)4095;
    int fd = tunix_shm_create(extent, O_CLOEXEC);
    if (fd < 0)
        return -1;
    void *memory = mmap(NULL, extent, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (memory != MAP_FAILED) {
        memcpy(memory, mapping, length);
        if (!munmap(memory, extent) && !tunix_shm_add_seals(fd, TU_SHM_SEAL_WRITE | TU_SHM_SEAL_SEAL)) {
            *size = length;
            return fd;
        }
    }
    close(fd);
    return -1;
}

static bool load_keymap(struct Seat *seat) {
    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_ENVIRONMENT_NAMES);
    if (!context)
        return false;
    struct xkb_keymap *map = xkb_keymap_new_from_names(context, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    if (!map)
        return false;
    char *mapping = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
    seat->keys = xkb_state_new(map);
    /* XKB keycodes are evdev codes plus eight. State is sized by the keymap. */
    const xkb_keycode_t max = xkb_keymap_max_keycode(map);
    if (max >= KEYCODE_OFFSET) {
        seat->key_count = (size_t)max - KEYCODE_OFFSET + 1;
        seat->pressed = calloc(seat->key_count, sizeof(*seat->pressed));
    }
    xkb_keymap_unref(map);
    if (mapping)
        seat->keymap_fd = keymap_file(mapping, &seat->keymap_size);
    free(mapping);
    return seat->keys && seat->pressed && seat->keymap_fd >= 0;
}

struct Seat *seat_start(struct Scene *scene, int fd, bool managed) {
    int type = 0;
    socklen_t len = sizeof(type);
    /* The display supervisor's receive-only descriptor has no socket
     * control right. Its creation already fixed the transport type. */
    if (!managed && (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_SEQPACKET)) {
        errno = EPROTOTYPE;
        return NULL;
    }
    struct Seat *seat = calloc(1, sizeof(*seat));
    if (!seat)
        return NULL;
    seat->scene = scene;
    seat->fd = seat->keymap_fd = -1;
    seat->x = scene->output->width / 2;
    seat->y = scene->output->height / 2;
    wl_list_init(&seat->devices);
    wl_list_init(&seat->keyboards);
    wl_list_init(&seat->pointers);
    if (!load_keymap(seat))
        goto failed;
    seat->global = wl_global_create(scene->display, &wl_seat_interface, SEAT_VERSION, seat, bind_seat);
    if (!seat->global)
        goto failed;
    if (!seat_resume(seat, fd))
        goto failed;
    return seat;
failed:
    seat_stop(seat);
    return NULL;
}

void seat_stop(struct Seat *seat) {
    if (!seat)
        return;
    if (seat->source)
        wl_event_source_remove(seat->source);
    if (seat->global)
        wl_global_destroy(seat->global);
    if (seat->fd >= 0)
        close(seat->fd);
    if (seat->keymap_fd >= 0)
        close(seat->keymap_fd);
    xkb_state_unref(seat->keys);
    free(seat->pressed);
    free(seat);
}

void seat_detach(struct Seat *seat) {
    if (!seat->active)
        return;
    seat->active = false;
    cancel(seat, 0);
    struct wl_resource *device;
    wl_resource_for_each(device, &seat->keyboards)
        wl_resource_set_user_data(device, NULL);
    wl_resource_for_each(device, &seat->pointers)
        wl_resource_set_user_data(device, NULL);
    capabilities(seat);
    wl_event_source_remove(seat->source);
    seat->source = NULL;
    close(seat->fd);
    seat->fd = -1;
}

bool seat_resume(struct Seat *seat, int fd) {
    if (seat->active)
        return false;
    seat->source = wl_event_loop_add_fd(wl_display_get_event_loop(seat->scene->display), fd,
                                       WL_EVENT_READABLE, dispatch, seat);
    if (!seat->source)
        return false;
    seat->fd = fd;
    seat->active = true;
    capabilities(seat);
    seat_scene_changed(seat);
    return true;
}

void seat_scene_changed(struct Seat *seat) {
    if (!seat || !seat->active)
        return;
    if (!seat->buttons)
        pointer_focus(seat, scene_pick(seat->scene, seat->x, seat->y));
    if (!seat->keyboard)
        keyboard_focus(seat, scene_top(seat->scene));
}

void seat_surface_gone(struct Seat *seat, struct wl_resource *surface) {
    if (!seat || !surface)
        return;
    if (seat->pointer == surface) {
        pointer_focus(seat, NULL);
        seat->buttons = 0;
    }
    if (seat->keyboard == surface)
        keyboard_focus(seat, NULL);
}
