// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "native_internal.h"
#include "graphics_session.h"

void native_fail(struct NativeDesktop* native) {
    native->seat->failed = true;
    wl_display_terminate(native->display);
}

static void input_reset(struct NativeDesktop* native, uint32_t time) {
    struct wlr_keyboard* keyboard = &native->keyboard;
    while (keyboard->num_keycodes) {
        struct wlr_keyboard_key_event event = {
            .time_msec = time,
            .keycode = keyboard->keycodes[keyboard->num_keycodes - 1],
            .state = WL_KEYBOARD_KEY_STATE_RELEASED,
            .update_state = true,
        };
        wlr_keyboard_notify_key(keyboard, &event);
    }
    // Input reports can restart after a VT switch or queue discontinuity.
    // Release the buttons this seat actually reported.
    while (native->pointer.button_count) {
        const uint32_t code = native->pointer.buttons[native->pointer.button_count - 1];
        struct wlr_pointer_button_event event = {&native->pointer, time, code,
                                                 WL_POINTER_BUTTON_STATE_RELEASED};
        wlr_pointer_notify_button(&native->pointer, &event);
    }
}

static void scroll_axis(struct NativeDesktop* native, uint32_t time, enum wl_pointer_axis axis,
                        int steps) {
    if (!steps)
        return;
    // Preserve sign and units without letting malformed coordinates overflow
    // the Wayland fixed-point delta or v120 event.
    if (steps < INT32_MIN / 3840 || steps > INT32_MAX / 3840)
        return;
    struct wlr_pointer_axis_event event = {
        .pointer = &native->pointer,
        .time_msec = time,
        .orientation = axis,
        .source = WL_POINTER_AXIS_SOURCE_WHEEL,
        .relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
        .delta = 15.0 * steps,
        .delta_discrete = WLR_POINTER_AXIS_DISCRETE_STEP * steps,
    };
    wl_signal_emit_mutable(&native->pointer.events.axis, &event);
}

static void consume_input(struct NativeDesktop* native, const struct tunix_seat_event* event) {
    struct wlr_pointer* pointer = &native->pointer;
    switch (event->kind) {
    case TU_SEAT_RESET:
        input_reset(native, event->time);
        break;
    case TU_SEAT_KEY: {
        struct wlr_keyboard_key_event key = {.time_msec = event->time,
                                             .keycode = event->a,
                                             .state = event->b ? WL_KEYBOARD_KEY_STATE_PRESSED
                                                               : WL_KEYBOARD_KEY_STATE_RELEASED,
                                             .update_state = true};
        if (event->a >= 0 && (event->b == 0 || event->b == 1))
            wlr_keyboard_notify_key(&native->keyboard, &key);
        break;
    }
    case TU_SEAT_MOTION: {
        struct wlr_pointer_motion_event motion = {pointer,  event->time, event->a,
                                                  event->b, event->a,    event->b};
        wl_signal_emit_mutable(&pointer->events.motion, &motion);
        break;
    }
    case TU_SEAT_MOTION_ABSOLUTE: {
        if (event->a < -1 || event->b < -1)
            return;
        struct wlr_pointer_motion_absolute_event motion = {
            .pointer = pointer,
            .time_msec = event->time,
            .x = event->a < 0 ? NAN : (double)event->a / INT32_MAX,
            .y = event->b < 0 ? NAN : (double)event->b / INT32_MAX,
        };
        wl_signal_emit_mutable(&pointer->events.motion_absolute, &motion);
        break;
    }
    case TU_SEAT_BUTTON: {
        struct wlr_pointer_button_event button = {pointer, event->time, event->a,
                                                  event->b ? WL_POINTER_BUTTON_STATE_PRESSED
                                                           : WL_POINTER_BUTTON_STATE_RELEASED};
        if (event->a >= 0 && (event->b == 0 || event->b == 1))
            wlr_pointer_notify_button(pointer, &button);
        break;
    }
    case TU_SEAT_SCROLL:
        scroll_axis(native, event->time, WL_POINTER_AXIS_HORIZONTAL_SCROLL, event->a);
        scroll_axis(native, event->time, WL_POINTER_AXIS_VERTICAL_SCROLL, event->b);
        break;
    default:
        return;
    }
    wl_signal_emit_mutable(&pointer->events.frame, pointer);
}

static void detach_input(struct NativeDesktop* native) {
    if (native->input_source) {
        wl_event_source_remove(native->input_source);
        native->input_source = NULL;
    }
    if (native->input >= 0) {
        close(native->input);
        native->input = -1;
        input_reset(native, 0);
    }
}

static int input_event(int fd, uint32_t mask, void* opaque) {
    struct NativeDesktop* native = opaque;
    // Share the event loop with client commits even during continuous input.
    for (unsigned i = 0; i < 64; ++i) {
        struct tunix_seat_event packet[TU_SEAT_PACKET_EVENTS];
        const ssize_t bytes = recv(fd, packet, sizeof(packet), MSG_TRUNC | MSG_DONTWAIT);
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes < 0 && errno == EAGAIN && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
            return 0;
        if (!bytes || (bytes < 0 && (mask & WL_EVENT_HANGUP))) {
            // display-srv can withdraw input before the park command arrives.
            detach_input(native);
            return 0;
        }
        if (bytes < 0 || (size_t)bytes > sizeof(packet) || (size_t)bytes % sizeof(packet[0])) {
            native_fail(native);
            return 0;
        }
        if (native->trace_input) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            native->input_received_at = as_ns(now);
        }
        for (size_t n = 0; n < (size_t)bytes / sizeof(packet[0]); ++n)
            consume_input(native, &packet[n]);
        if (native->input_batch)
            native->input_batch(native->input_batch_context);
    }
    return 0;
}

static bool attach_input(struct NativeDesktop* native, int input) {
    native->input = input;
    native->input_source = wl_event_loop_add_fd(wl_display_get_event_loop(native->display), input,
                                                WL_EVENT_READABLE, input_event, native);
    return native->input_source != NULL;
}

// No park acknowledgment until every worker has stopped reading its front.
// Retire extensions first, so the primary remains owned throughout teardown.
static bool retire_all(struct NativeDesktop* seat) {
    for (struct NativeDesktop* head = seat->next; head; head = head->next)
        if (!native_park(head))
            return false;
    return native_park(seat);
}

static bool finish_park(struct NativeDesktop* seat) {
    for (struct NativeDesktop* head = seat; head; head = head->next)
        if (native_frame_pending(head))
            return true;
    if (!seat->asleep && !retire_all(seat))
        return false;
    seat->park_pending = seat->asleep = false;
    if (seat->scope >= 0)
        close(seat->scope);
    seat->scope = -1;
    return send(seat->control, "p", 1, MSG_NOSIGNAL) == 1;
}

// Idle blanking is cancellable until all outstanding submissions retire.
// A VT handoff takes precedence and drops the reusable scope entirely.
static bool stop_scanout(struct NativeDesktop* seat) {
    for (struct NativeDesktop* head = seat; head; head = head->next)
        if (native_frame_pending(head))
            return true;
    if (!retire_all(seat))
        return false;
    seat->asleep = true;
    seat->sleep_requested = false;
    wlr_log(WLR_DEBUG, "All seat scanouts retired for idle");
    return true;
}

static bool restore_scanout(struct NativeDesktop* seat) {
    // Input and output scope can return after an arbitrarily long absence.
    // Re-identify the bootstrap output through policy before using any
    // ordinal. The subscription's initial snapshot restores the whole seat.
    seat->asleep = false;
    if (seat->topology)
        return native_apply_topology(seat);
    if (!seat->ready && (seat->metadata.flags & TU_DISPLAY_REPORTS_CHANGES)) {
        seat->connector = TU_DISPLAY_CONNECTED_OUTPUT;
        if (!native_open_lease(seat, seat->scope) || !native_start_monitor(seat))
            return false;
        if (seat->monitor >= 0) {
            seat->synchronizing = true;
            return true;
        }
    }
    for (struct NativeDesktop* head = seat; head; head = head->next) {
        // Reopen the bootstrap connector for admission even when its host
        // viewer has left. It remains dark until the watcher sees a return.
        if (head->disabled || (head->detached && (head != seat || seat->monitor >= 0)))
            continue;
        if (!(head->pool || head->lease.lease || head->gpu.fd >= 0) &&
            !native_open_lease(head, seat->scope))
            return false;
        if (!head->detached && !native_enable(head))
            return false;
    }
    return native_publish(seat);
}

bool native_power(struct NativeDesktop* seat, bool on) {
    if (!seat || !seat->ready || seat->park_pending || seat->scope < 0)
        return false;
    // A blanked output won't complete a new front until wake.
    if (!on && seat->ending_preview) {
        seat->ending_preview = false;
        if (send(seat->control, "c", 1, MSG_DONTWAIT | MSG_NOSIGNAL) != 1) {
            native_fail(seat);
            return false;
        }
    }
    if (on) {
        if (seat->sleep_requested) {
            seat->sleep_requested = false;
            for (struct NativeDesktop* head = seat; head; head = head->next)
                wl_event_source_timer_update(head->frame_timer, 1);
        }
        if (seat->asleep ? restore_scanout(seat) : (!seat->topology || native_apply_topology(seat)))
            return true;
    } else {
        if (seat->asleep)
            return true;
        for (struct NativeDesktop* head = seat; head; head = head->next)
            if (!(head->metadata.flags & TU_DISPLAY_RETIRE_BLANKS))
                return false;
        seat->sleep_requested = true;
        if (stop_scanout(seat))
            return true;
    }
    native_fail(seat);
    return false;
}

void native_complete_frame(struct NativeDesktop* native) {
    if (native->seat->park_pending) {
        if (!finish_park(native->seat))
            native_fail(native);
    } else if (native->seat->sleep_requested) {
        if (!stop_scanout(native->seat))
            native_fail(native);
    } else if (native_publish(native)) {
        if (native->retired && native->enabled)
            native->retired(native->retire_context);
        if (native->seat->topology && !native_apply_topology(native->seat))
            native_fail(native);
    }
}

void native_watch(struct NativeDesktop* seat, void (*transition)(void*, unsigned), void* context) {
    seat->transition = transition;
    seat->transition_context = context;
}

bool native_lock(struct NativeDesktop* seat, const struct tunix_lock_request* request) {
    if (!seat || !seat->ready || seat->scope < 0 || seat->park_pending)
        return false;
    // The console default keeps the original one-byte handshake.
    const ssize_t bytes = request->layout == TU_LOCK_CONSOLE ? 1 : sizeof(*request);
    return send(seat->control, request, bytes, MSG_NOSIGNAL | MSG_DONTWAIT) == bytes;
}

static int control_event(int fd, uint32_t mask, void* opaque) {
    struct NativeDesktop* native = opaque;
    struct tunix_seat_transition change;
    const ssize_t count = recv(fd, &change, sizeof(change), MSG_TRUNC | MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || (errno == EAGAIN && !(mask & WL_EVENT_HANGUP))))
        return 0;
    if (count == 0 ||
        (count == sizeof(change) && !change.reserved && change.operation == TU_SEAT_END_SESSION)) {
        wl_display_terminate(native->display);
        return 0;
    }
    if (count == sizeof(change) && !change.reserved) {
        if (change.operation == TU_SEAT_SUSPEND_OUTPUT && native->scope >= 0 &&
            !native->park_pending) {
            native_stop_monitor(native);
            native->ending_preview = false;
            native->sleep_requested = false;
            native->park_pending = true;
            detach_input(native);
            if (native->transition)
                native->transition(native->transition_context, change.operation);
            for (struct NativeDesktop* head = native; head; head = head->next) {
                if (!native_suspend_output(head)) {
                    native_fail(native);
                    return 0;
                }
            }
            if (finish_park(native))
                return 0;
        } else if (change.operation == TU_SEAT_LOCKED && native->scope < 0 &&
                   !native->park_pending) {
            if (native->transition)
                native->transition(native->transition_context, change.operation);
            return 0;
        } else if (change.operation == TU_SEAT_RESUME_OUTPUT && native->scope < 0 &&
                   !native->park_pending && change.display_fd >= 0 && change.seat_fd >= 0) {
            native->ready = false;
            if (native->transition)
                native->transition(native->transition_context, change.operation);
            native->scope = change.display_fd;
            if (restore_scanout(native) && attach_input(native, change.seat_fd))
                return 0; // Acknowledge after every new head has retired its first frame.
            if (native->input < 0)
                close(change.seat_fd);
        }
    }
    native_fail(native);
    return 0;
}

static bool backend_start(struct wlr_backend* base) {
    struct NativeDesktop* native = wl_container_of(base, native, backend);
    for (struct NativeDesktop* head = native; head; head = head->next)
        wl_signal_emit_mutable(&base->events.new_output, &head->output);
    wl_signal_emit_mutable(&base->events.new_input, &native->keyboard.base);
    wl_signal_emit_mutable(&base->events.new_input, &native->pointer.base);
    return true;
}

static void backend_destroy(struct wlr_backend* base) {
    struct NativeDesktop* native = wl_container_of(base, native, backend);
    native_stop(native);
}

static const struct wlr_backend_impl backend_impl = {.start = backend_start,
                                                     .destroy = backend_destroy};
static const struct wlr_pointer_impl pointer_impl = {.name = "Tunix seat"};

struct NativeDesktop* native_allocate_head(struct wl_display* display, struct NativeDesktop* seat,
                                           bool accelerated, unsigned connector) {
    struct NativeDesktop* head = calloc(1, sizeof(*head));
    if (!head)
        return NULL;
    head->seat = seat ? seat : head;
    head->connector = connector;
    head->display = display;
    head->monitor = head->scope = head->control = head->input = head->gpu.fd = -1;
    head->request[0] = head->request[1] = -1;
    head->completion[0] = head->completion[1] = -1;
    head->synchronous = getenv("TUNIX_SYNC_PRESENT") != NULL;
    head->accelerated = accelerated;
    head->stats.enabled = getenv("TUNIX_DESKTOP_PROFILE") != NULL;
    head->inject_slow_present = seat && head->stats.enabled && getenv("TUNIX_TEST_SLOW_FOLLOWERS");
    struct wl_event_loop* loop = wl_display_get_event_loop(display);
    if (!seat) {
        wlr_backend_init(&head->backend, &backend_impl);
        head->backend.buffer_caps = WLR_BUFFER_CAP_DATA_PTR;
        wlr_pointer_init(&head->pointer, &pointer_impl, "Tunix pointer");
        wlr_keyboard_init(&head->keyboard, NULL, "Tunix keyboard");
    }
    native_init_presenter(head, loop);
    return head;
}

struct NativeDesktop* native_create(struct wl_display* display, bool accelerated) {
    struct NativeDesktop* seat =
        native_allocate_head(display, NULL, accelerated, TU_DISPLAY_CONNECTED_OUTPUT);
    if (!seat)
        return NULL;
    seat->control = request_session();
    int input = -1;
    int scope = seat->control < 0 ? -1 : negotiate(seat->control, &input, false);
    const bool opened = scope >= 0 && input >= 0 && native_start_seat(seat, scope);
    seat->scope = scope;
    if (opened && attach_input(seat, input)) {
        seat->control_source =
            wl_event_loop_add_fd(wl_display_get_event_loop(display), seat->control,
                                 WL_EVENT_READABLE, control_event, seat);
        if (seat->control_source)
            return seat;
    }
    if (input >= 0 && seat->input < 0)
        close(input);
    native_stop(seat);
    return NULL;
}

struct NativeDesktop* native_next(struct NativeDesktop* head) {
    return head->next;
}

void native_trace_input(struct NativeDesktop* native, bool trace, void (*batch)(void*),
                        void* context) {
    native->trace_input = trace;
    native->input_batch = batch;
    native->input_batch_context = context;
}

uint64_t native_input_received(const struct NativeDesktop* native) {
    return native->input_received_at;
}

struct wlr_allocator* native_allocator(struct NativeDesktop* native) {
    return &native->allocator;
}

struct wlr_backend* native_backend(struct NativeDesktop* native) {
    return &native->backend;
}

struct wlr_output* native_output(struct NativeDesktop* native) {
    return &native->output;
}

struct wlr_renderer* native_renderer(struct NativeDesktop* native) {
    if (!native->accelerated)
        return wlr_pixman_renderer_create();
    struct Accel* gpu = accel_create(native->gpu.provider);
    if (!gpu)
        return NULL;
    for (struct NativeDesktop* head = native; head; head = head->next)
        if (!accel_supports(gpu, head->gpu.provider, head->metadata.import_layouts))
            goto failed;
    if (!accel_publish(gpu, native->display))
        goto failed;
    for (struct NativeDesktop* head = native; head; head = head->next)
        head->accel = gpu;
    return accel_renderer(gpu);
failed:
    wlr_renderer_destroy(accel_renderer(gpu));
    return NULL;
}

bool native_scanouts_presented(const struct NativeDesktop* seat) {
    for (const struct NativeDesktop* head = seat; head; head = head->next)
        if (!head->detached && !head->disabled && !head->had_frame)
            return false;
    return true;
}

bool native_publish(struct NativeDesktop* native) {
    native = native->seat;
    if (native->ending_preview && native_scanouts_presented(native) &&
        !native_preview(native, false)) {
        native_fail(native);
        return false;
    }
    if (!native->ready) {
        if (native->synchronizing || native->park_pending || !native_scanouts_presented(native))
            return true;
        if (!native_start_monitor(native)) {
            native_fail(native);
            return false;
        }
        if (send(native->control, "r", 1, MSG_NOSIGNAL) != 1) {
            native_fail(native);
            return false;
        }
        native->ready = true;
        if (native->inventory_changed)
            native->inventory_changed(native->attach_context);
        wlr_log(WLR_DEBUG, "All native outputs ready");
    }
    return true;
}

void native_on_retired(struct NativeDesktop* native, void (*callback)(void*), void* context) {
    native->retired = callback;
    native->retire_context = context;
}

bool native_failed(const struct NativeDesktop* native) {
    return native->failed;
}

void native_stop(struct NativeDesktop* native) {
    native_stop_monitor(native);
    while (native->next) {
        struct NativeDesktop* head = native->next;
        native->next = head->next;
        head->next = NULL;
        native_stop(head);
    }
    native_stop_presenter(native);
    detach_input(native);
    native_park(native);
    if (native->scope >= 0)
        close(native->scope);
    if (native->control_source)
        wl_event_source_remove(native->control_source);
    if (native->frame_timer)
        wl_event_source_remove(native->frame_timer);
    if (native->control >= 0)
        close(native->control);
    if (native == native->seat) {
        wlr_keyboard_finish(&native->keyboard);
        wlr_pointer_finish(&native->pointer);
    }
    report_frames(&native->stats, native->output.name);
    wlr_output_destroy(&native->output);
    wlr_allocator_destroy(&native->allocator);
    wlr_drm_format_set_finish(&native->formats);
    if (native == native->seat)
        wlr_backend_finish(&native->backend);
    free(native->rectangles);
    free(native);
}
