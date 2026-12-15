#include "native.h"
#include "accel.h"
#include "graphics_session.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <tunix/display_frame.h>
#include <tunix/display_metadata.h>
#include <tunix/display_selection.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_damage_ring.h>
#include <wlr/util/log.h>

// Published by the Wayland thread with present_submitted. The presenter
// writes the completion fields before publishing present_complete.
struct PresentJob {
    struct wlr_buffer *buffer;
    struct timespec started, retired;
    struct NativeFrameTiming timing;
    size_t rectangles;
    uint32_t commit;
    uint64_t source_ticket;
    bool delay, success;
};

struct NativeDesktop {
    struct wlr_backend backend;
    struct wlr_output output;
    struct wlr_allocator allocator;
    struct wlr_keyboard keyboard;
    struct wlr_pointer pointer;
    struct wlr_drm_format_set formats;
    struct wl_display *display;
    struct wl_event_source *control_source, *input_source, *frame_timer;
    struct tunix_pixel_output lease;
    struct tunix_display_pool *pool;
    struct NativeSource *sources;
    struct tunix_gpu_output gpu;
    struct tunix_display_metadata metadata;
    struct Accel *accel;
    uint64_t provider;
    struct tunix_display_damage *rectangles;
    size_t rectangle_capacity;
    struct PresentJob job;
    pthread_t presenter;
    int request[2], completion[2];
    struct wl_event_source *completion_source;
    unsigned job_state;
    void (*retired)(void *);
    void *retire_context;
    bool synchronous, presenter_started, park_pending, delay_present;
    struct wlr_buffer *buffer;
    int control, input;
    uint32_t presented;
    struct timespec frame_started_at, presented_at;
    struct NativeFrameTiming timing;
    uint64_t input_received_at;
    void (*input_batch)(void *);
    void *input_batch_context;
    bool trace_input;
    unsigned width, height;
    bool failed, ready, enabled, accelerated;
};

static uint64_t as_ns(struct timespec time) {
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static void fail(struct NativeDesktop *native) {
    native->failed = true;
    wl_display_terminate(native->display);
}

// The swapchain may drop a wrapper when it is reconfigured. The provider
// source stays enrolled and can back a later wrapper until this output parks.
struct NativeSource {
    struct NativeSource *next;
    struct tunix_display_source *handle;
    struct wlr_buffer *wrapper;
    uint32_t *pixels;
    uint32_t stride;
    pixman_region32_t damage;
    bool held, full;
};

struct NativeBuffer {
    struct wlr_buffer buffer;
    struct NativeDesktop *owner;
    struct NativeSource *source;
    uint32_t *pixels;
    uint32_t stride;
};

static void scanout_buffer_destroy(struct wlr_buffer *buffer) {
    struct NativeBuffer *storage = wl_container_of(buffer, storage, buffer);
    wlr_buffer_finish(buffer);
    if (storage->source)
        storage->source->wrapper = NULL;
    else
        storage->owner->buffer = NULL;
    free(storage);
}

static bool scanout_pixels(struct wlr_buffer *buffer, uint32_t flags, void **data,
                           uint32_t *format, size_t *stride) {
    (void)flags;
    struct NativeBuffer *storage = wl_container_of(buffer, storage, buffer);
    if (!storage->pixels || (storage->source && storage->source->held))
        return false;
    *data = storage->pixels;
    *stride = storage->stride;
    *format = DRM_FORMAT_XRGB8888;
    return true;
}

static void scanout_done(struct wlr_buffer *buffer) {
    (void)buffer;
}

static const struct wlr_buffer_impl scanout_buffer = {
    .destroy = scanout_buffer_destroy,
    .begin_data_ptr_access = scanout_pixels,
    .end_data_ptr_access = scanout_done,
};

static struct wlr_buffer *scanout_allocate(struct wlr_allocator *allocator, int width, int height,
                                         const struct wlr_drm_format *format) {
    struct NativeDesktop *native = wl_container_of(allocator, native, allocator);
    if ((!native->pool && !native->lease.lease && native->gpu.fd < 0) || native->buffer ||
        (unsigned)width != native->width || (unsigned)height != native->height ||
        format->format != DRM_FORMAT_XRGB8888)
        return NULL;

    // The scene aliases leased pixels. Frame scheduling is held until the
    // worker returns its buffer reference, so writes cannot overlap scanout.
    struct NativeBuffer *storage = calloc(1, sizeof(*storage));
    if (!storage)
        return NULL;
    storage->pixels = native->lease.pixels;
    storage->stride = native->lease.stride;
    if (native->pool) {
        struct NativeSource *source = native->sources;
        while (source && source->wrapper)
            source = source->next;
        if (!source) {
            source = calloc(1, sizeof(*source));
            if (!source || tunix_display_pool_grow(native->pool, &source->handle,
                                                   &source->pixels, &source->stride)) {
                free(source);
                free(storage);
                return NULL;
            }
            pixman_region32_init(&source->damage);
            source->full = true;
            source->next = native->sources;
            native->sources = source;
        }
        storage->source = source;
        storage->pixels = source->pixels;
        storage->stride = source->stride;
        source->wrapper = &storage->buffer;
    }
    storage->owner = native;
    wlr_buffer_init(&storage->buffer, &scanout_buffer, width, height);
    if (!native->pool)
        native->buffer = &storage->buffer;
    return &storage->buffer;
}

static void allocator_destroy(struct wlr_allocator *allocator) {
    (void)allocator; // The backend owns the allocator and output together.
}

static const struct wlr_allocator_interface allocator_impl = {
    .create_buffer = scanout_allocate, .destroy = allocator_destroy,
};

static bool output_test(struct wlr_output *output, const struct wlr_output_state *state) {
    struct NativeDesktop *native = wl_container_of(output, native, output);
    const uint32_t allowed = WLR_OUTPUT_STATE_BACKEND_OPTIONAL | WLR_OUTPUT_STATE_BUFFER |
                             WLR_OUTPUT_STATE_ENABLED | WLR_OUTPUT_STATE_MODE;
    if (state->committed & ~allowed)
        return false;
    if ((state->committed & WLR_OUTPUT_STATE_MODE) &&
        (state->mode_type != WLR_OUTPUT_STATE_MODE_CUSTOM ||
         (unsigned)state->custom_mode.width != native->width ||
         (unsigned)state->custom_mode.height != native->height))
        return false;
    if (native->pool && (state->committed & WLR_OUTPUT_STATE_BUFFER)) {
        for (struct NativeSource *source = native->sources; source; source = source->next)
            if (source->wrapper && state->buffer == source->wrapper)
                return !source->held;
        return false;
    }
    return !(state->committed & WLR_OUTPUT_STATE_BUFFER) ||
           ((native->lease.lease || native->gpu.fd >= 0) && state->buffer == native->buffer);
}

static const struct wlr_drm_format_set *output_formats(struct wlr_output *output, uint32_t caps) {
    struct NativeDesktop *native = wl_container_of(output, native, output);
    return (caps & WLR_BUFFER_CAP_DATA_PTR) ? &native->formats : NULL;
}

static int frame_ready(void *opaque) {
    struct NativeDesktop *native = opaque;
    if (!native->enabled || native_frame_pending(native))
        return 0;
    if (native->presented) {
        struct wlr_output_event_present event = {.commit_seq = native->presented,
            .when = native->presented_at, .presented = true};
        // The driver reports retirement, without a hardware vblank timestamp.
        wlr_output_send_present(&native->output, &event);
        native->presented = 0;
    }
    wlr_output_send_frame(&native->output);
    return 0;
}

static size_t stage_damage(struct NativeDesktop *native, const pixman_region32_t *damage) {
    int count = 0;
    const pixman_box32_t *boxes = NULL;
    if (damage)
        boxes = pixman_region32_rectangles(damage, &count);
    wlr_log(WLR_DEBUG, "Native output present (%d damage boxes)", count);
    if ((size_t)count > native->rectangle_capacity) {
        void *next = realloc(native->rectangles, (size_t)count * sizeof(*native->rectangles));
        if (next) {
            native->rectangles = next;
            native->rectangle_capacity = count;
        } else {
            count = 0; // Full present if the damage list cannot be staged.
        }
    }
    for (int i = 0; i < count; ++i)
        native->rectangles[i] = (struct tunix_display_damage){boxes[i].x1, boxes[i].y1,
            boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1};
    return count;
}

enum { present_idle, present_submitted, present_complete };

static ssize_t present_signal(int fd, char *byte, bool write_signal) {
    ssize_t result;
    do {
        result = write_signal ? write(fd, byte, 1) : read(fd, byte, 1);
    } while (result < 0 && errno == EINTR);
    return result;
}

static void present_job(struct NativeDesktop *native) {
    struct PresentJob *job = &native->job;
    if (job->delay) {
        // Benchmark injection. Models waiting for a completion on this path.
        struct timespec delay = {.tv_nsec = 8000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {}
    }
    if (job->timing.paint) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        job->timing.present = job->timing.exported = as_ns(now);
    }
    job->success = native->accelerated
        ? accel_present(native->accel, &native->gpu,
                        job->timing.paint ? &job->timing.exported : NULL)
        : native->pool ? tunix_display_pool_accept(native->pool) == 0
        : tunix_display_reclaim(&native->lease, job->source_ticket) == 0;
    clock_gettime(CLOCK_MONOTONIC, &job->retired);
    if (job->timing.paint)
        job->timing.retired = as_ns(job->retired);
}

static void *present_worker(void *opaque) {
    struct NativeDesktop *native = opaque;
    char request;
    while (present_signal(native->request[0], &request, false) == 1 && request == 'p') {
        if (__atomic_load_n(&native->job_state, __ATOMIC_ACQUIRE) != present_submitted)
            break;
        present_job(native);
        __atomic_store_n(&native->job_state, present_complete, __ATOMIC_RELEASE);
        if (present_signal(native->completion[1], &request, true) != 1)
            break;
    }
    close(native->completion[1]);
    return NULL;
}

static bool accept_present(struct NativeDesktop *native) {
    const struct PresentJob *job = &native->job;
    native->timing = job->timing;
    if (!job->success) {
        fail(native);
        return false;
    }
    for (struct NativeSource *source = native->sources; source; source = source->next) {
        if (!source->held)
            continue;
        int ready = tunix_display_source_ready(source->handle);
        if (ready < 0) { fail(native); return false; }
        if (ready) {
            source->held = false;
            wlr_buffer_unlock(source->wrapper);
        }
    }
    native->presented = job->commit;
    native->presented_at = job->retired;
    if (!native->enabled)
        return true;

    int delay_ms = 1;
    // An output without vblank feedback still needs a software frame clock.
    const int32_t refresh = native->output.refresh > 0 ? native->output.refresh : 60000;
    const int64_t elapsed_ns = as_ns(job->retired) - as_ns(job->started);
    const int64_t remaining_ns = 1000000000000ll / refresh - elapsed_ns;
    if (remaining_ns > 0)
        delay_ms = (remaining_ns + 999999) / 1000000;
    return wl_event_source_timer_update(native->frame_timer, delay_ms) == 0;
}

static bool park(struct NativeDesktop *native);

static int present_event(int fd, uint32_t mask, void *opaque) {
    (void)mask;
    struct NativeDesktop *native = opaque;
    char completion;
    if (present_signal(fd, &completion, false) != 1 ||
        __atomic_load_n(&native->job_state, __ATOMIC_ACQUIRE) != present_complete) {
        fail(native);
        return 0;
    }
    wlr_buffer_unlock(native->job.buffer);
    native->job.buffer = NULL;
    __atomic_store_n(&native->job_state, present_idle, __ATOMIC_RELEASE);
    if (!accept_present(native)) {
        fail(native);
        return 0;
    }
    if (native->park_pending) {
        native->park_pending = false;
        if (!park(native) || send(native->control, "p", 1, MSG_NOSIGNAL) != 1)
            fail(native);
    } else if (native_publish(native) && native->retired) {
        native->retired(native->retire_context);
    }
    return 0;
}

bool native_frame_pending(const struct NativeDesktop *native) {
    return __atomic_load_n(&native->job_state, __ATOMIC_ACQUIRE) != present_idle;
}

static bool output_commit(struct wlr_output *output, const struct wlr_output_state *state) {
    struct NativeDesktop *native = wl_container_of(output, native, output);
    if (!output_test(output, state))
        return false;
    if (state->committed & WLR_OUTPUT_STATE_ENABLED)
        native->enabled = state->enabled;
    if (!native->enabled)
        return wl_event_source_timer_update(native->frame_timer, 0) == 0;
    if (!(state->committed & WLR_OUTPUT_STATE_BUFFER))
        return native_frame_pending(native) ||
               wl_event_source_timer_update(native->frame_timer, 1) == 0;
    if (native_frame_pending(native) || (native->accelerated && !accel_flush(native->accel)))
        return false;
    if (native->accelerated)
        wlr_log(WLR_DEBUG, "Native output present (GPU)");

    const pixman_region32_t *damage = state->committed & WLR_OUTPUT_STATE_DAMAGE ? &state->damage : NULL;
    native->job = (struct PresentJob){
        .started = native->frame_started_at, .timing = native->timing,
        .commit = output->commit_seq + 1, .delay = native->delay_present,
        .rectangles = (native->accelerated || native->pool) ? 0 : stage_damage(native, damage),
    };
    // Submit while the damage snapshot and scene buffer are still owned by
    // this thread. A successful commit leaves the pixels busy until reclaim.
    if (native->pool) {
        struct NativeBuffer *buffer = wl_container_of(state->buffer, buffer, buffer);
        struct NativeSource *source = buffer->source;
        // Damage is relative to the preceding display frame. Each backing
        // accumulates changes since its own last upload, including frames
        // shown from other sources. Lost region storage requests a full upload.
        for (struct NativeSource *s = native->sources; s; s = s->next) {
            if (!s->full && (!damage || !pixman_region32_union(&s->damage, &s->damage, damage))) {
                pixman_region32_clear(&s->damage);
                s->full = true;
            }
        }
        native->job.rectangles = stage_damage(native, source->full ? NULL : &source->damage);
        if (tunix_display_source_submit(source->handle, native->rectangles, native->job.rectangles)) {
            fail(native);
            return false;
        }
        pixman_region32_clear(&source->damage);
        source->full = false;
        source->held = true;
        wlr_buffer_lock(state->buffer);
    } else if (!native->accelerated &&
        tunix_display_submit(&native->lease, native->rectangles, native->job.rectangles,
                             &native->job.source_ticket)) {
        fail(native);
        return false;
    }
    if (native->synchronous) {
        present_job(native);
        return accept_present(native);
    }

    // The scene can still process client messages, but frame_pending holds
    // redraws until retirement. The worker never touches wlroots objects.
    native->job.buffer = wlr_buffer_lock(state->buffer);
    __atomic_store_n(&native->job_state, present_submitted, __ATOMIC_RELEASE);
    char request = 'p';
    if (present_signal(native->request[1], &request, true) == 1)
        return true;
    __atomic_store_n(&native->job_state, present_idle, __ATOMIC_RELEASE);
    wlr_buffer_unlock(native->job.buffer);
    native->job.buffer = NULL;
    fail(native);
    return false;
}

static void output_destroy(struct wlr_output *output) {
    wlr_output_finish(output);
}

static const struct wlr_output_impl output_impl = {
    .test = output_test, .commit = output_commit,
    .get_primary_formats = output_formats, .destroy = output_destroy,
};

static void input_reset(struct NativeDesktop *native, uint32_t time) {
    struct wlr_keyboard *keyboard = &native->keyboard;
    while (keyboard->num_keycodes) {
        struct wlr_keyboard_key_event event = {
            .time_msec = time, .keycode = keyboard->keycodes[keyboard->num_keycodes - 1],
            .state = WL_KEYBOARD_KEY_STATE_RELEASED, .update_state = true,
        };
        wlr_keyboard_notify_key(keyboard, &event);
    }
    // Input reports can restart after a VT switch or queue discontinuity.
    // Release the buttons this seat actually reported.
    while (native->pointer.button_count) {
        const uint32_t code = native->pointer.buttons[native->pointer.button_count - 1];
        struct wlr_pointer_button_event event = {&native->pointer, time, code, WL_POINTER_BUTTON_STATE_RELEASED};
        wlr_pointer_notify_button(&native->pointer, &event);
    }
}

static void scroll_axis(struct NativeDesktop *native, uint32_t time, enum wl_pointer_axis axis, int steps) {
    if (!steps)
        return;
    // Preserve sign and units without letting malformed coordinates overflow
    // the Wayland fixed-point delta or v120 event.
    if (steps < INT32_MIN / 3840 || steps > INT32_MAX / 3840)
        return;
    struct wlr_pointer_axis_event event = {
        .pointer = &native->pointer, .time_msec = time, .orientation = axis,
        .source = WL_POINTER_AXIS_SOURCE_WHEEL,
        .relative_direction = WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
        .delta = 15.0 * steps, .delta_discrete = WLR_POINTER_AXIS_DISCRETE_STEP * steps,
    };
    wl_signal_emit_mutable(&native->pointer.events.axis, &event);
}

static void consume_input(struct NativeDesktop *native, const struct tunix_seat_event *event) {
    struct wlr_pointer *pointer = &native->pointer;
    switch (event->kind) {
    case TU_SEAT_RESET:
        input_reset(native, event->time);
        break;
    case TU_SEAT_KEY: {
        struct wlr_keyboard_key_event key = {.time_msec = event->time, .keycode = event->a,
            .state = event->b ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
            .update_state = true};
        if (event->a >= 0 && (event->b == 0 || event->b == 1))
            wlr_keyboard_notify_key(&native->keyboard, &key);
        break;
    }
    case TU_SEAT_MOTION: {
        struct wlr_pointer_motion_event motion = {pointer, event->time, event->a, event->b, event->a, event->b};
        wl_signal_emit_mutable(&pointer->events.motion, &motion);
        break;
    }
    case TU_SEAT_MOTION_ABSOLUTE: {
        if (event->a < -1 || event->b < -1)
            return;
        struct wlr_pointer_motion_absolute_event motion = {
            .pointer = pointer, .time_msec = event->time,
            .x = event->a < 0 ? NAN : (double)event->a / INT32_MAX,
            .y = event->b < 0 ? NAN : (double)event->b / INT32_MAX,
        };
        wl_signal_emit_mutable(&pointer->events.motion_absolute, &motion);
        break;
    }
    case TU_SEAT_BUTTON: {
        struct wlr_pointer_button_event button = {pointer, event->time, event->a,
            event->b ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED};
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

static void detach_input(struct NativeDesktop *native) {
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

static int input_event(int fd, uint32_t mask, void *opaque) {
    struct NativeDesktop *native = opaque;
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
            fail(native);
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

static bool open_lease(struct NativeDesktop *native, int scope) {
    int error = native->accelerated ? tunix_display_begin_gpu_output(scope, TU_DISPLAY_CONNECTED_OUTPUT, &native->gpu, &native->metadata) :
        tunix_display_pool_begin(scope, TU_DISPLAY_CONNECTED_OUTPUT, &native->metadata, &native->pool);
    if (!native->accelerated && error && errno == ENOTSUP)
        error = tunix_display_begin_output(scope, TU_DISPLAY_CONNECTED_OUTPUT, &native->lease, &native->metadata);
    close(scope);
    if (error)
        return false;
    native->width = native->accelerated ? native->gpu.width : native->pool ? native->metadata.width : native->lease.width;
    native->height = native->accelerated ? native->gpu.height : native->pool ? native->metadata.height : native->lease.height;
    if (native->accelerated && native->accel && native->provider != native->gpu.provider) {
        errno = ESTALE;
        return false;
    }
    native->provider = native->accelerated ? native->gpu.provider : 0;
    if (!native->width || !native->height || native->width > INT_MAX / 4 ||
        native->height > INT_MAX || native->lease.stride > INT_MAX) {
        errno = EOVERFLOW;
        return false;
    }
    return true;
}

static bool attach_input(struct NativeDesktop *native, int input) {
    native->input = input;
    native->input_source = wl_event_loop_add_fd(wl_display_get_event_loop(native->display), input,
                                                WL_EVENT_READABLE, input_event, native);
    return native->input_source != NULL;
}

static bool suspend_output(struct NativeDesktop *native) {
    detach_input(native);
    if (native->output.enabled) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_enabled(&state, false);
        const bool disabled = wlr_output_commit_state(&native->output, &state);
        wlr_output_state_finish(&state);
        if (!disabled)
            return false;
    }

    return true;
}

static bool park(struct NativeDesktop *native) {
    if (!suspend_output(native) || native_frame_pending(native))
        return false;

    bool retired = true;
    if (native->pool) {
        // Stop device reads, including those of the last displayed front.
        // The output is disabled and the presenter has joined this epoch.
        retired = tunix_display_pool_end(native->pool) == 0;
        native->pool = NULL;
        for (struct NativeSource *s = native->sources; s; s = s->next) {
            if (s->held) {
                s->held = false;
                wlr_buffer_unlock(s->wrapper);
            }
        }
    }
    // Destroy every reference to leased pixels before the lease can unmap.
    wlr_swapchain_destroy(native->output.swapchain);
    native->output.swapchain = NULL;
    while (native->sources) {
        struct NativeSource *s = native->sources;
        if (s->wrapper)
            return false;
        native->sources = s->next;
        pixman_region32_fini(&s->damage);
        free(s);
    }
    if (!retired || native->buffer)
        return false;
    native->presented = 0;
    if (native->gpu.fd >= 0)
        return tunix_display_end_gpu(&native->gpu) == 0;
    return !native->lease.lease || tunix_display_end(&native->lease) == 0;
}

bool native_enable(struct NativeDesktop *native) {
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    native->output.phys_width = native->metadata.physical_width_mm;
    native->output.phys_height = native->metadata.physical_height_mm;
    wlr_output_state_set_custom_mode(&state, native->width, native->height, native->metadata.refresh_mhz);
    const bool enabled = wlr_output_commit_state(&native->output, &state);
    wlr_output_state_finish(&state);
    return enabled;
}

static int control_event(int fd, uint32_t mask, void *opaque) {
    struct NativeDesktop *native = opaque;
    struct tunix_seat_transition change;
    const ssize_t count = recv(fd, &change, sizeof(change), MSG_TRUNC | MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || (errno == EAGAIN && !(mask & WL_EVENT_HANGUP))))
        return 0;
    if (count == 0 || (count == sizeof(change) && !change.reserved && change.operation == TU_SEAT_END_SESSION)) {
        wl_display_terminate(native->display);
        return 0;
    }
    if (count == sizeof(change) && !change.reserved) {
        if (change.operation == TU_SEAT_SUSPEND_OUTPUT && native->enabled) {
            if (suspend_output(native)) {
                if (native_frame_pending(native)) {
                    native->park_pending = true;
                    return 0;
                }
                if (park(native) && send(fd, "p", 1, MSG_NOSIGNAL) == 1)
                    return 0;
            }
        } else if (change.operation == TU_SEAT_RESUME_OUTPUT && !native->enabled &&
                   !native->park_pending && !native_frame_pending(native) &&
                   change.display_fd >= 0 && change.seat_fd >= 0) {
            native->ready = false;
            if (open_lease(native, change.display_fd) && attach_input(native, change.seat_fd) &&
                native_enable(native))
                return 0; // Acknowledge when the first new frame has retired.
            if (native->input < 0)
                close(change.seat_fd);
        }
    }
    fail(native);
    return 0;
}

static bool backend_start(struct wlr_backend *base) {
    struct NativeDesktop *native = wl_container_of(base, native, backend);
    wl_signal_emit_mutable(&base->events.new_output, &native->output);
    wl_signal_emit_mutable(&base->events.new_input, &native->keyboard.base);
    wl_signal_emit_mutable(&base->events.new_input, &native->pointer.base);
    return true;
}

static void backend_destroy(struct wlr_backend *base) {
    struct NativeDesktop *native = wl_container_of(base, native, backend);
    native_stop(native);
}

static const struct wlr_backend_impl backend_impl = {.start = backend_start, .destroy = backend_destroy};
static const struct wlr_pointer_impl pointer_impl = {.name = "Tunix seat"};

struct NativeDesktop *native_create(struct wl_display *display, bool accelerated) {
    struct NativeDesktop *native = calloc(1, sizeof(*native));
    if (!native)
        return NULL;
    native->display = display;
    native->control = native->input = native->gpu.fd = -1;
    native->request[0] = native->request[1] = -1;
    native->completion[0] = native->completion[1] = -1;
    native->synchronous = getenv("TUNIX_SYNC_PRESENT") != NULL;
    native->accelerated = accelerated;
    struct wl_event_loop *loop = wl_display_get_event_loop(display);
    wlr_backend_init(&native->backend, &backend_impl);
    native->backend.buffer_caps = WLR_BUFFER_CAP_DATA_PTR;
    wlr_allocator_init(&native->allocator, &allocator_impl, WLR_BUFFER_CAP_DATA_PTR);
    wlr_pointer_init(&native->pointer, &pointer_impl, "Tunix pointer");
    wlr_keyboard_init(&native->keyboard, NULL, "Tunix keyboard");
    struct wlr_output_state initial;
    wlr_output_state_init(&initial);
    wlr_output_init(&native->output, &native->backend, &output_impl, loop, &initial);
    wlr_output_state_finish(&initial);
    wlr_output_set_description(&native->output, "Tunix foreground display");
    native->frame_timer = wl_event_loop_add_timer(loop, frame_ready, native);

    native->control = request_session();
    if (native->control >= 0 && native->frame_timer &&
        wlr_drm_format_set_add(&native->formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR) &&
        wlr_drm_format_set_add(&native->formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID)) {
        int input = -1;
        int scope = negotiate(native->control, &input, false);
        if (scope >= 0 && input >= 0 && open_lease(native, scope) && attach_input(native, input)) {
            char name[48];
            snprintf(name, sizeof(name), "TUNIX-%llu-%llu", (unsigned long long)native->metadata.provider,
                     (unsigned long long)native->metadata.output);
            wlr_output_set_name(&native->output, name);
            native->control_source = wl_event_loop_add_fd(loop, native->control, WL_EVENT_READABLE,
                                                          control_event, native);
            if (native->control_source) {
                if (native->synchronous)
                    return native;
                if (!pipe2(native->request, O_CLOEXEC) && !pipe2(native->completion, O_CLOEXEC)) {
                    native->completion_source = wl_event_loop_add_fd(
                        loop, native->completion[0], WL_EVENT_READABLE, present_event, native);
                    if (native->completion_source && !pthread_create(
                            &native->presenter, NULL, present_worker, native)) {
                        native->presenter_started = true;
                        return native;
                    }
                }
            }
        }
        if (input >= 0 && native->input < 0)
            close(input);
        if (scope >= 0 && input < 0)
            close(scope);
    }
    native_stop(native);
    return NULL;
}

void native_trace_input(struct NativeDesktop *native, bool trace,
                        void (*batch)(void *), void *context) {
    native->trace_input = trace;
    native->input_batch = batch;
    native->input_batch_context = context;
}

uint64_t native_input_received(const struct NativeDesktop *native) {
    return native->input_received_at;
}

struct wlr_allocator *native_allocator(struct NativeDesktop *native) {
    return &native->allocator;
}

struct wlr_backend *native_backend(struct NativeDesktop *native) {
    return &native->backend;
}

struct wlr_output *native_output(struct NativeDesktop *native) {
    return &native->output;
}

struct wlr_renderer *native_renderer(struct NativeDesktop *native) {
    if (!native->accelerated)
        return wlr_pixman_renderer_create();
    native->accel = accel_create(native->display, native->gpu.provider);
    return native->accel ? accel_renderer(native->accel) : NULL;
}

void native_begin_frame(struct NativeDesktop *native, bool profile, bool delay_present) {
    clock_gettime(CLOCK_MONOTONIC, &native->frame_started_at);
    native->delay_present = delay_present;
    native->timing = (struct NativeFrameTiming){.paint = profile ? as_ns(native->frame_started_at) : 0};
}

struct NativeFrameTiming native_frame_timing(const struct NativeDesktop *native) {
    return native->timing;
}

bool native_publish(struct NativeDesktop *native) {
    if (!native->ready && native->presented) {
        if (send(native->control, "r", 1, MSG_NOSIGNAL) != 1) {
            fail(native);
            return false;
        }
        native->ready = true;
    }
    return true;
}

void native_on_retired(struct NativeDesktop *native, void (*callback)(void *), void *context) {
    native->retired = callback;
    native->retire_context = context;
}

bool native_failed(const struct NativeDesktop *native) {
    return native->failed;
}

void native_stop(struct NativeDesktop *native) {
    if (native->completion_source)
        wl_event_source_remove(native->completion_source);
    if (native->presenter_started) {
        // Queue stop after any outstanding job. A child may temporarily
        // inherit the pipe on fork, so its writers cannot govern shutdown.
        char stop = 's';
        present_signal(native->request[1], &stop, true);
    }
    if (native->request[1] >= 0)
        close(native->request[1]);
    // Pending work owns the image, lease and damage until this join. A
    // one-byte completion cannot fill an empty pipe during shutdown.
    if (native->presenter_started) {
        pthread_join(native->presenter, NULL);
        if (native->job.buffer)
            wlr_buffer_unlock(native->job.buffer);
        __atomic_store_n(&native->job_state, present_idle, __ATOMIC_RELEASE);
    } else if (native->completion[1] >= 0) {
        close(native->completion[1]);
    }
    if (native->request[0] >= 0)
        close(native->request[0]);
    if (native->completion[0] >= 0)
        close(native->completion[0]);
    park(native);
    if (native->control_source)
        wl_event_source_remove(native->control_source);
    if (native->frame_timer)
        wl_event_source_remove(native->frame_timer);
    if (native->control >= 0)
        close(native->control);
    wlr_keyboard_finish(&native->keyboard);
    wlr_pointer_finish(&native->pointer);
    wlr_output_destroy(&native->output);
    wlr_allocator_destroy(&native->allocator);
    wlr_drm_format_set_finish(&native->formats);
    wlr_backend_finish(&native->backend);
    free(native->rectangles);
    free(native);
}
