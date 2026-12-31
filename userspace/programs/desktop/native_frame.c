// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "native_internal.h"
#include <drm_fourcc.h>

// The swapchain may drop a wrapper when it is reconfigured. The provider
// source stays enrolled and can back a later wrapper until this output parks.
struct NativeSource {
    struct NativeSource* next;
    struct tunix_display_source* handle;
    struct wlr_buffer* wrapper;
    uint32_t* pixels;
    uint32_t stride;
    pixman_region32_t damage;
    bool held, full;
};

struct NativeBuffer {
    struct wlr_buffer buffer;
    struct NativeDesktop* owner;
    struct NativeSource* source;
    uint32_t* pixels;
    uint32_t stride;
};

static void scanout_buffer_destroy(struct wlr_buffer* buffer) {
    struct NativeBuffer* storage = wl_container_of(buffer, storage, buffer);
    wlr_buffer_finish(buffer);
    if (storage->source)
        storage->source->wrapper = NULL;
    else
        storage->owner->buffer = NULL;
    free(storage);
}

static bool scanout_pixels(struct wlr_buffer* buffer, uint32_t flags, void** data, uint32_t* format,
                           size_t* stride) {
    (void)flags;
    struct NativeBuffer* storage = wl_container_of(buffer, storage, buffer);
    if (!storage->pixels || (storage->source && storage->source->held))
        return false;
    *data = storage->pixels;
    *stride = storage->stride;
    *format = DRM_FORMAT_XRGB8888;
    return true;
}

static void scanout_done(struct wlr_buffer* buffer) {
    (void)buffer;
}

static const struct wlr_buffer_impl scanout_buffer = {
    .destroy = scanout_buffer_destroy,
    .begin_data_ptr_access = scanout_pixels,
    .end_data_ptr_access = scanout_done,
};

static struct wlr_buffer* scanout_allocate(struct wlr_allocator* allocator, int width, int height,
                                           const struct wlr_drm_format* format) {
    struct NativeDesktop* native = wl_container_of(allocator, native, allocator);
    if ((!native->pool && !native->lease.lease && native->gpu.fd < 0) || native->buffer ||
        (unsigned)width != native->width || (unsigned)height != native->height ||
        format->format != DRM_FORMAT_XRGB8888)
        return NULL;

    // The scene aliases leased pixels. Frame scheduling is held until the
    // worker returns its buffer reference, so writes cannot overlap scanout.
    struct NativeBuffer* storage = calloc(1, sizeof(*storage));
    if (!storage)
        return NULL;
    storage->pixels = native->lease.pixels;
    storage->stride = native->lease.stride;
    if (native->pool) {
        struct NativeSource* source = native->sources;
        while (source && source->wrapper)
            source = source->next;
        if (!source) {
            source = calloc(1, sizeof(*source));
            if (!source || tunix_display_pool_grow(native->pool, &source->handle, &source->pixels,
                                                   &source->stride)) {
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

static void allocator_destroy(struct wlr_allocator* allocator) {
    (void)allocator; // The backend owns the allocator and output together.
}

static const struct wlr_allocator_interface allocator_impl = {
    .create_buffer = scanout_allocate,
    .destroy = allocator_destroy,
};

// wlroots has already checked visibility, cursors, color and scene
// transforms. This lease can only present an entire immutable image at
// device resolution. Leave all cropping, zoom and overlays to the renderer.
static int scanout_leaf(struct NativeDesktop* native, const struct wlr_output_state* state) {
    const struct wlr_fbox* src = &state->buffer_src_box;
    const struct wlr_box* dst = &state->buffer_dst_box;
    const struct tunix_display_metadata* meta = &native->metadata;
    if (!native->accelerated || !native->accel || native->gpu.fd < 0 || !meta->revision ||
        !(meta->flags & TU_DISPLAY_RENDER_IMPORT) ||
        meta->render_provider != native->gpu.provider ||
        native->output.transform != WL_OUTPUT_TRANSFORM_NORMAL ||
        (state->committed & (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_TRANSFORM)) ||
        !state->buffer || (uint32_t)state->buffer->width != native->width ||
        (uint32_t)state->buffer->height != native->height || src->x || src->y || dst->x || dst->y ||
        ((src->width || src->height) &&
         (src->width != native->width || src->height != native->height)) ||
        (uint32_t)dst->width != native->width || (uint32_t)dst->height != native->height)
        return -1;
    return accel_scanout_leaf(native->accel, state->buffer, meta->import_layouts);
}

static bool output_test(struct wlr_output* output, const struct wlr_output_state* state) {
    struct NativeDesktop* native = wl_container_of(output, native, output);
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
        for (struct NativeSource* source = native->sources; source; source = source->next)
            if (source->wrapper && state->buffer == source->wrapper)
                return !source->held;
        return false;
    }
    if (!(state->committed & WLR_OUTPUT_STATE_BUFFER))
        return true;
    if (state->buffer == native->buffer)
        return native->lease.lease || native->gpu.fd >= 0;
    return scanout_leaf(native, state) >= 0;
}

static const struct wlr_drm_format_set* output_formats(struct wlr_output* output, uint32_t caps) {
    struct NativeDesktop* native = wl_container_of(output, native, output);
    return (caps & WLR_BUFFER_CAP_DATA_PTR) ? &native->formats : NULL;
}

static int frame_ready(void* opaque) {
    struct NativeDesktop* native = opaque;
    if (!native->enabled || native->seat->sleep_requested || native_frame_pending(native))
        return 0;
    if (native->presented) {
        struct wlr_output_event_present event = {
            .commit_seq = native->presented, .when = native->presented_at, .presented = true};
        // The driver reports retirement, without a hardware vblank timestamp.
        wlr_output_send_present(&native->output, &event);
        native->presented = 0;
    }
    wlr_output_send_frame(&native->output);
    return 0;
}

static size_t stage_damage(struct NativeDesktop* native, const pixman_region32_t* damage) {
    int count = 0;
    const pixman_box32_t* boxes = NULL;
    if (damage)
        boxes = pixman_region32_rectangles(damage, &count);
    wlr_log(WLR_DEBUG, "Native output present (%d damage boxes)", count);
    if ((size_t)count > native->rectangle_capacity) {
        void* next = realloc(native->rectangles, (size_t)count * sizeof(*native->rectangles));
        if (next) {
            native->rectangles = next;
            native->rectangle_capacity = count;
        } else {
            count = 0; // Full present if the damage list cannot be staged.
        }
    }
    for (int i = 0; i < count; ++i)
        native->rectangles[i] = (struct tunix_display_damage){
            boxes[i].x1, boxes[i].y1, boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1};
    return count;
}

enum { present_idle, present_submitted, present_complete };

static ssize_t present_signal(int fd, char* byte, bool write_signal) {
    ssize_t result;
    do {
        result = write_signal ? write(fd, byte, 1) : read(fd, byte, 1);
    } while (result < 0 && errno == EINTR);
    return result;
}

static void present_job(struct NativeDesktop* native) {
    struct PresentJob* job = &native->job;
    if (job->delay || native->inject_slow_present) {
        // Test-only completion latency. Hold this head's lease and buffer,
        // without stalling the primary present worker or Wayland loop.
        struct timespec delay = {.tv_nsec = native->inject_slow_present ? 80000000 : 8000000};
        while (nanosleep(&delay, &delay) && errno == EINTR) {
        }
    }
    if (job->timing.paint) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        job->timing.present = job->timing.exported = as_ns(now);
    }
    if (job->scanout_leaf >= 0) {
        // The driver pins the selected texture until a fenced replacement
        // or lease retirement. Acknowledgement releases our submission pin.
        job->success = tunix_display_present_gpu(&native->gpu, job->scanout_leaf) == 0;
    } else if (native->accelerated) {
        job->success = accel_present(job->target, &native->gpu, job->layouts,
                                     job->timing.paint ? &job->timing.exported : NULL);
    } else if (native->pool) {
        job->success = tunix_display_pool_accept(native->pool) == 0;
    } else {
        job->success = tunix_display_reclaim(&native->lease, job->source_ticket) == 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &job->retired);
    if (job->timing.paint)
        job->timing.retired = as_ns(job->retired);
}

static void* present_worker(void* opaque) {
    struct NativeDesktop* native = opaque;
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

void native_feedback(struct NativeDesktop* native, uint64_t pressed_ns) {
    if (!native->enabled || native->seat->sleep_requested)
        return;
    const bool pending = native_frame_pending(native);
    if (!pending && !native->presented)
        return; // After idle, wlroots can already draw immediately.

    struct timespec sample;
    if (clock_gettime(CLOCK_MONOTONIC, &sample))
        return;
    if (advance_feedback(&native->pacing, frame_period_ns(native->output.refresh),
                         as_ns(native->frame_started_at), pressed_ns, as_ns(sample), pending) &&
        wl_event_source_timer_update(native->frame_timer, 1) < 0)
        native_fail(native);
}

static bool accept_present(struct NativeDesktop* native) {
    const struct PresentJob* job = &native->job;
    native->timing = job->timing;
    if (!job->success) {
        native_fail(native);
        return false;
    }
    for (struct NativeSource* source = native->sources; source; source = source->next) {
        if (!source->held)
            continue;
        int ready = tunix_display_source_ready(source->handle);
        if (ready < 0) {
            native_fail(native);
            return false;
        }
        if (ready) {
            source->held = false;
            wlr_buffer_unlock(source->wrapper);
        }
    }
    if (native->stats.enabled) {
        account_frame(&native->stats, &job->timing, (uint64_t)native->width * native->height,
                      job->damaged, job->staged, native->accelerated, job->scanout_leaf >= 0);
        if (native->inject_slow_present && job->timing.paint) {
            native->stats.delayed++;
            native->stats.peer_frames += native->seat->stats.frames - job->primary_frames;
        }
    }
    native->had_frame = true;
    native->presented = job->commit;
    native->presented_at = job->retired;
    if (!native->enabled)
        return true;

    const uint64_t elapsed_ns = as_ns(job->retired) - as_ns(job->started);
    const int delay_ms =
        next_frame_delay_ms(&native->pacing, frame_period_ns(native->output.refresh), elapsed_ns);
    return wl_event_source_timer_update(native->frame_timer, delay_ms) == 0;
}

static int present_event(int fd, uint32_t mask, void* opaque) {
    (void)mask;
    struct NativeDesktop* native = opaque;
    char completion;
    if (present_signal(fd, &completion, false) != 1 ||
        __atomic_load_n(&native->job_state, __ATOMIC_ACQUIRE) != present_complete) {
        native_fail(native);
        return 0;
    }
    wlr_buffer_unlock(native->job.buffer);
    native->job.buffer = NULL;
    __atomic_store_n(&native->job_state, present_idle, __ATOMIC_RELEASE);
    if (!accept_present(native)) {
        native_fail(native);
        return 0;
    }
    native_complete_frame(native);
    return 0;
}

bool native_frame_pending(const struct NativeDesktop* native) {
    return __atomic_load_n(&native->job_state, __ATOMIC_ACQUIRE) != present_idle;
}

static bool output_commit(struct wlr_output* output, const struct wlr_output_state* state) {
    struct NativeDesktop* native = wl_container_of(output, native, output);
    if (!output_test(output, state))
        return false;
    if (state->committed & WLR_OUTPUT_STATE_ENABLED)
        native->enabled = state->enabled;
    if (!native->enabled)
        return wl_event_source_timer_update(native->frame_timer, 0) == 0;
    if (!(state->committed & WLR_OUTPUT_STATE_BUFFER))
        return native_frame_pending(native) ||
               wl_event_source_timer_update(native->frame_timer, 1) == 0;
    if (native_frame_pending(native))
        return false;
    int leaf = -1;
    struct AccelTarget* target = NULL;
    if (native->accelerated) {
        if (state->buffer == native->buffer)
            target = accel_flush(native->accel, state->buffer);
        else
            leaf = scanout_leaf(native, state);
        if (!target && leaf < 0)
            return false;
        wlr_log(WLR_DEBUG, "Native output present (%s)", target ? "GPU" : "direct");
    }

    const pixman_region32_t* damage =
        state->committed & WLR_OUTPUT_STATE_DAMAGE ? &state->damage : NULL;
    native->job = (struct PresentJob){
        .target = target,
        .scanout_leaf = leaf,
        .layouts = native->metadata.import_layouts,
        .started = native->frame_started_at,
        .timing = native->timing,
        .commit = output->commit_seq + 1,
        .delay = native->delay_present,
        .rectangles = (native->accelerated || native->pool) ? 0 : stage_damage(native, damage),
    };
    // Submit while the damage snapshot and scene buffer are still owned by
    // this thread. A successful commit leaves the pixels busy until reclaim.
    if (native->pool) {
        struct NativeBuffer* buffer = wl_container_of(state->buffer, buffer, buffer);
        struct NativeSource* source = buffer->source;
        // Damage is relative to the preceding display frame. Each backing
        // accumulates changes since its own last upload, including frames
        // shown from other sources. Lost region storage requests a full upload.
        for (struct NativeSource* s = native->sources; s; s = s->next) {
            if (!s->full && (!damage || !pixman_region32_union(&s->damage, &s->damage, damage))) {
                pixman_region32_clear(&s->damage);
                s->full = true;
            }
        }
        native->job.rectangles = stage_damage(native, source->full ? NULL : &source->damage);
        if (tunix_display_source_submit(source->handle, native->rectangles,
                                        native->job.rectangles)) {
            native_fail(native);
            return false;
        }
        pixman_region32_clear(&source->damage);
        source->full = false;
        source->held = true;
        wlr_buffer_lock(state->buffer);
    } else if (!native->accelerated &&
               tunix_display_submit(&native->lease, native->rectangles, native->job.rectangles,
                                    &native->job.source_ticket)) {
        native_fail(native);
        return false;
    }
    if (native->stats.enabled) {
        const uint64_t area = (uint64_t)native->width * native->height;
        native->job.damaged = damaged_pixels(damage, area);
        native->job.primary_frames = native->seat->stats.frames;
        if (!native->accelerated) {
            if (!native->job.rectangles)
                native->job.staged = area;
            for (size_t i = 0; i < native->job.rectangles; ++i) {
                const struct tunix_display_damage* box = &native->rectangles[i];
                native->job.staged += (uint64_t)box->width * box->height;
            }
        }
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
    native_fail(native);
    return false;
}

static void output_destroy(struct wlr_output* output) {
    wlr_output_finish(output);
}

static const struct wlr_output_impl output_impl = {
    .test = output_test,
    .commit = output_commit,
    .get_primary_formats = output_formats,
    .destroy = output_destroy,
};

bool native_suspend_output(struct NativeDesktop* native) {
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

bool native_park(struct NativeDesktop* native) {
    if (!native_suspend_output(native) || native_frame_pending(native))
        return false;

    bool retired = true;
    if (native->pool) {
        // Stop device reads, including those of the last displayed front.
        // The output is disabled and the presenter has joined this epoch.
        retired = tunix_display_pool_end(native->pool) == 0;
        native->pool = NULL;
        for (struct NativeSource* s = native->sources; s; s = s->next) {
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
        struct NativeSource* s = native->sources;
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

bool native_enable(struct NativeDesktop* native) {
    // Enabling can attach an empty modeset image outside render_frame.
    // Never attribute the whole VT absence to the last scene's frame.
    native->timing = (struct NativeFrameTiming){0};
    native->pacing = (struct NativePacing){0};
    native->delay_present = false;
    clock_gettime(CLOCK_MONOTONIC, &native->frame_started_at);
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    native->output.phys_width = native->metadata.physical_width_mm;
    native->output.phys_height = native->metadata.physical_height_mm;
    wlr_output_state_set_custom_mode(&state, native->width, native->height,
                                     native->metadata.refresh_mhz);
    const bool enabled = wlr_output_commit_state(&native->output, &state);
    wlr_output_state_finish(&state);
    return enabled;
}

void native_init_output(struct NativeDesktop* head, struct wl_event_loop* loop) {
    struct wlr_output_state initial;
    wlr_output_state_init(&initial);
    wlr_output_init(&head->output, &head->seat->backend, &output_impl, loop, &initial);
    wlr_output_state_finish(&initial);
    wlr_output_set_description(&head->output, "Tunix foreground display");
}

void native_init_presenter(struct NativeDesktop* head, struct wl_event_loop* loop) {
    wlr_allocator_init(&head->allocator, &allocator_impl, WLR_BUFFER_CAP_DATA_PTR);
    native_init_output(head, loop);
    head->frame_timer = wl_event_loop_add_timer(loop, frame_ready, head);
}

bool native_start_presenter(struct NativeDesktop* head) {
    if (head->synchronous)
        return true;
    if (pipe2(head->request, O_CLOEXEC) || pipe2(head->completion, O_CLOEXEC))
        return false;
    head->completion_source =
        wl_event_loop_add_fd(wl_display_get_event_loop(head->display), head->completion[0],
                             WL_EVENT_READABLE, present_event, head);
    head->presenter_started =
        head->completion_source && !pthread_create(&head->presenter, NULL, present_worker, head);
    return head->presenter_started;
}

void native_stop_presenter(struct NativeDesktop* native) {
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
}

void native_begin_frame(struct NativeDesktop* native, bool profile, bool delay_present) {
    clock_gettime(CLOCK_MONOTONIC, &native->frame_started_at);
    native->delay_present = delay_present;
    native->timing = (struct NativeFrameTiming){
        .paint = (profile || native->stats.enabled) ? as_ns(native->frame_started_at) : 0};
}

struct NativeFrameTiming native_frame_timing(const struct NativeDesktop* native) {
    return native->timing;
}

bool native_capture_id(struct NativeDesktop* native, struct tunix_capture_source* source) {
    if (!native || !native->enabled || !native->metadata.revision)
        return false;
    source->provider = native->metadata.provider;
    source->revision = native->metadata.revision;
    source->output = native->metadata.output;
    source->width = native->width;
    source->height = native->height;
    source->transform = native->output.transform;
    return true;
}

bool native_read_pixels(struct NativeDesktop* native, struct wlr_buffer* buffer, uint32_t* pixels) {
    if (!buffer || (unsigned)buffer->width != native->width ||
        (unsigned)buffer->height != native->height)
        return false;
    if (native->accelerated)
        return accel_read_pixels(native->accel, buffer, pixels);
    void* data;
    size_t stride;
    uint32_t format;
    if (!wlr_buffer_begin_data_ptr_access(buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
                                          &stride))
        return false;
    const size_t row = native->width * sizeof(*pixels);
    const bool valid = format == DRM_FORMAT_XRGB8888 && stride >= row;
    if (valid)
        for (unsigned y = 0; y < native->height; ++y)
            memcpy(pixels + (size_t)y * native->width, (const char*)data + y * stride, row);
    wlr_buffer_end_data_ptr_access(buffer);
    return valid;
}
