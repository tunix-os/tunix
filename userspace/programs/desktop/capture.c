// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "ext-image-capture-source-v1-server.h"
#include <sys/mman.h>
#include <tunix/checked_copy.h>
#include <tunix/ipc.h>
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/render/pass.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>

// A source is private to one connection and output incarnation. Its handle
// can disappear immediately after create_session. wlroots keeps using the
// embedded source until the last session's destroy signal has returned.
struct Share {
    struct wlr_ext_image_capture_source_v1 base;
    struct wl_list link, sessions;
    struct wl_listener handle;
    struct wl_event_source* reap;
    struct wl_client* client;
    struct Output* output;
    struct tunix_capture_source id;
    int grant;
    bool paint, asked, stopped;
};

struct Stream {
    struct Share* share;
    struct wl_list link;
    struct wl_listener destroy, sampled;
    struct wlr_ext_image_copy_capture_session_v1* session;
    bool cursors;
    // A weak cache, detached when the wl_buffer disappears or is replaced.
    struct wl_listener released;
    struct wlr_buffer* buffer;
    void* mapping;
    size_t bytes, offset, stride;
};

// The presenter owns the submitted framebuffer. The event loop keeps at
// most one snapshot per requested cursor treatment until completion, shared
// by all subscribers. No producer lease ever depends on a recorder.
struct Capture {
    struct wl_list sources;
    uint32_t* pixels[2];
    bool valid[2], taking, revoking, submitted;
    struct wlr_box shot;
    struct timespec time;
};

static struct Capture* get_capture(struct Output* output) {
    if (!output->capture) {
        output->capture = calloc(1, sizeof(*output->capture));
        if (output->capture)
            wl_list_init(&output->capture->sources);
    }
    return output->capture;
}

static void collect(struct Output* output) {
    struct Capture* c = output->capture;
    if (!c || c->revoking || !wl_list_empty(&c->sources) || c->shot.width)
        return;
    free(c->pixels[0]);
    free(c->pixels[1]);
    free(c);
    output->capture = NULL;
}

static void unmap(struct Stream* stream) {
    if (!stream->buffer)
        return;
    wl_list_remove(&stream->released.link);
    munmap(stream->mapping, stream->bytes);
    stream->buffer = NULL;
}

static void released(struct wl_listener* listener, void* data) {
    (void)data;
    struct Stream* stream = wl_container_of(listener, stream, released);
    unmap(stream);
}

// Ordinary texture imports have read-only mappings. Acquire write access
// only to a real shared object, never a file, and bound the copy to visible
// pixels. Even a valid mapping may fault after another process truncates it.
static bool destination(struct Stream* stream, struct wlr_buffer* buffer) {
    if (stream->buffer == buffer)
        return true;
    unmap(stream);
    struct wlr_shm_attributes a;
    struct tunix_capture_source* id = &stream->share->id;
    size_t row = (size_t)id->width * sizeof(uint32_t);
    if (!wlr_buffer_get_shm(buffer, &a) || a.format != DRM_FORMAT_XRGB8888 ||
        a.width != (int)id->width || a.height != (int)id->height || a.offset < 0 || a.stride <= 0 ||
        (size_t)a.stride < row || tunix_shm_get_seals(a.fd) < 0)
        return false;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0)
        return false;
    off_t base = a.offset - a.offset % page;
    size_t offset = a.offset - base, end = (size_t)(a.height - 1) * a.stride + row;
    struct stat st;
    if (fstat(a.fd, &st) || st.st_size < a.offset || (size_t)(st.st_size - a.offset) < end)
        return false;
    void* dst = mmap(NULL, offset + end, PROT_READ | PROT_WRITE, MAP_SHARED, a.fd, base);
    if (dst == MAP_FAILED)
        return false;
    stream->mapping = dst;
    stream->bytes = offset + end;
    stream->stride = a.stride;
    stream->offset = offset;
    stream->buffer = buffer;
    subscribe(&buffer->events.destroy, &stream->released, released);
    return true;
}

static bool copy_pixels(struct Stream* stream, const uint32_t* pixels) {
    uint8_t* dst = (uint8_t*)stream->mapping + stream->offset;
    size_t row = (size_t)stream->share->id.width * sizeof(*pixels);
    uint32_t height = stream->share->id.height;
    if (row == stream->stride)
        return !tunix_copy_checked(dst, pixels, height * row);
    for (size_t y = 0; y < height; y++)
        if (tunix_copy_checked(dst + y * stream->stride, (const uint8_t*)pixels + y * row, row))
            return false;
    return true;
}

static void finish(void* data) {
    struct Share* s = data;
    s->reap = NULL;
    s->stopped = true;
    if (s->handle.notify)
        wl_list_remove(&s->handle.link);
    if (s->grant >= 0)
        close(s->grant);
    dismiss_prompt(s->output->desktop, s);
    wl_list_remove(&s->link);
    wlr_ext_image_capture_source_v1_finish(&s->base);
    collect(s->output);
    free(s);
}

static void retire(struct Share* s) {
    if (s->stopped)
        return;
    s->stopped = true;
    if (s->grant >= 0) {
        close(s->grant);
        s->grant = -1;
    }
    dismiss_prompt(s->output->desktop, s);
    s->reap =
        wl_event_loop_add_idle(wl_display_get_event_loop(s->output->desktop->display), finish, s);
    if (!s->reap)
        wl_client_post_no_memory(s->client);
}

static void handle_gone(struct wl_listener* listener, void* data) {
    (void)data;
    struct Share* s = wl_container_of(listener, s, handle);
    wl_list_remove(&listener->link);
    listener->notify = NULL;
    if (wl_list_empty(&s->sessions))
        retire(s);
}

static void forget_frame(struct wl_listener* listener, void* data) {
    (void)data;
    wl_list_remove(&listener->link);
    listener->notify = NULL;
}

static void session_gone(struct wl_listener* listener, void* data) {
    (void)data;
    struct Stream* stream = wl_container_of(listener, stream, destroy);
    struct Share* s = stream->share;
    if (stream->sampled.notify)
        forget_frame(&stream->sampled, NULL);
    wl_list_remove(&stream->destroy.link);
    wl_list_remove(&stream->link);
    unmap(stream);
    free(stream);
    if (wl_list_empty(&s->sessions))
        retire(s);
}

static void consent(void* opaque, bool allowed) {
    struct Share* s = opaque;
    if (allowed && !s->stopped) {
        s->id.flags = s->output->desktop->allow_stream ? TU_CAPTURE_STREAM : 0;
        s->grant = tunix_capture_grant(wl_client_get_fd(s->client), &s->id);
        if (s->grant < 0)
            wlr_log_errno(WLR_ERROR, "Capture grant refused");
    }
    if (s->grant < 0)
        retire(s);
    else
        wlr_output_schedule_frame(s->output->wlr);
}

static void new_session(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, capture_session);
    struct wlr_ext_image_copy_capture_session_v1* session = data;
    struct Share* s = wl_container_of(session->source, s, base);
    if (s->stopped)
        return;
    struct Stream* stream = calloc(1, sizeof(*stream));
    if (!stream) {
        wl_client_post_no_memory(s->client);
        retire(s);
        return;
    }
    stream->session = session;
    stream->share = s;
    stream->cursors = s->paint;
    wl_list_insert(&s->sessions, &stream->link);
    subscribe(&session->events.destroy, &stream->destroy, session_gone);
    if (!s->asked) {
        s->asked = true;
        char* label = NULL;
        if (asprintf(&label, "Share monitor %llu (%ux%u) with process %d?",
                     (unsigned long long)s->output->id, s->id.width, s->id.height, s->id.pid) < 0 ||
            !capture_prompt(desktop, label, consent, s))
            retire(s);
        free(label);
    }
}

static void start(struct wlr_ext_image_capture_source_v1* source, bool cursors) {
    struct Share* s = wl_container_of(source, s, base);
    s->paint = cursors;
}

static void request(struct wlr_ext_image_capture_source_v1* source, bool schedule) {
    struct Share* s = wl_container_of(source, s, base);
    // Subsequent requests wait for real damage. A recorder cannot drive
    // an idle monitor into an unlimited repaint loop by returning buffers.
    if (schedule && s->grant >= 0)
        wlr_output_schedule_frame(s->output->wlr);
}

static void copy(struct wlr_ext_image_capture_source_v1* source,
                 struct wlr_ext_image_copy_capture_frame_v1* frame,
                 struct wlr_ext_image_capture_source_v1_frame_event* event) {
    (void)event;
    struct Share* s = wl_container_of(source, s, base);
    struct Capture* c = s->output->capture;
    struct Stream* stream;
    wl_list_for_each(stream, &s->sessions, link) {
        if (stream->session->frame != frame)
            continue;
        if (!stream->sampled.notify || s->stopped)
            return;
        if (!c->valid[stream->cursors]) {
            wlr_ext_image_copy_capture_frame_v1_fail(
                frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
            return;
        }
        if (!destination(stream, frame->buffer)) {
            wlr_ext_image_copy_capture_frame_v1_fail(
                frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
            return;
        }
        struct tunix_capture_source id = s->id;
        if (!native_capture_id(s->output->native, &id) || tunix_capture_deliver(s->grant, &id)) {
            retire(s);
            return;
        }
        if (copy_pixels(stream, c->pixels[stream->cursors]))
            wlr_ext_image_copy_capture_frame_v1_ready(frame, id.transform, &c->time);
        else
            wlr_ext_image_copy_capture_frame_v1_fail(
                frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        if (!(id.flags & TU_CAPTURE_STREAM))
            retire(s);
        return;
    }
}

static void create_source(struct wl_client* client, struct wl_resource* manager, uint32_t id,
                          struct wl_resource* resource) {
    static const struct wlr_ext_image_capture_source_v1_interface impl = {
        .start = start,
        .request_frame = request,
        .copy_frame = copy,
    };
    struct wlr_output* wlr = wlr_output_from_resource(resource);
    struct Output* output = wlr ? wlr->data : NULL;
    struct Desktop* desktop = wl_resource_get_user_data(manager);
    struct tunix_capture_source identity = {0};
    if (!output || output->desktop != desktop || !desktop->running || desktop->idle.locking ||
        desktop->idle.blanked || desktop->idle.parked ||
        !native_capture_id(output->native, &identity)) {
        wlr_ext_image_capture_source_v1_create_resource(NULL, client, id);
        return;
    }
    struct Share* s = calloc(1, sizeof(*s));
    if (!s || !get_capture(output)) {
        free(s);
        wl_client_post_no_memory(client);
        return;
    }
    wlr_ext_image_capture_source_v1_init(&s->base, &impl);
    s->base.shm_formats = malloc(sizeof(uint32_t));
    if (!s->base.shm_formats) {
        wlr_ext_image_capture_source_v1_finish(&s->base);
        free(s);
        collect(output);
        wl_client_post_no_memory(client);
        return;
    }
    *s->base.shm_formats = DRM_FORMAT_XRGB8888;
    s->base.shm_formats_len = 1;
    s->base.width = identity.width;
    s->base.height = identity.height;
    s->id = identity;
    wl_client_get_credentials(client, &s->id.pid, &s->id.uid, NULL);
    s->client = client;
    s->output = output;
    s->grant = -1;
    wl_list_init(&s->sessions);
    wl_list_insert(&output->capture->sources, &s->link);
    if (!wlr_ext_image_capture_source_v1_create_resource(&s->base, client, id)) {
        finish(s);
        return;
    }
    s->handle.notify = handle_gone;
    wl_resource_add_destroy_listener(wl_client_get_object(client, id), &s->handle);
}

static void destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void bind_output(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct ext_output_image_capture_source_manager_v1_interface impl = {
        .destroy = destroy,
        .create_source = create_source,
    };
    struct wl_resource* resource = wl_resource_create(
        client, &ext_output_image_capture_source_manager_v1_interface, version, id);
    if (!resource)
        wl_client_post_no_memory(client);
    else
        wl_resource_set_implementation(resource, &impl, data, NULL);
}

bool start_capture(struct Desktop* desktop) {
    if (!desktop->native)
        return true;
    struct wlr_ext_image_copy_capture_manager_v1* copy =
        wlr_ext_image_copy_capture_manager_v1_create(desktop->display, 1);
    if (!copy ||
        !wl_global_create(desktop->display, &ext_output_image_capture_source_manager_v1_interface,
                          1, desktop, bind_output))
        return false;
    subscribe(&copy->events.new_session, &desktop->capture_session, new_session);
    return true;
}

void revoke_output(struct Output* output) {
    if (!output->capture)
        return;
    output->capture->revoking = true;
    struct Share *s, *next;
    wl_list_for_each_safe(s, next, &output->capture->sources, link) {
        if (s->reap)
            wl_event_source_remove(s->reap);
        finish(s);
    }
    output->capture->revoking = false;
    output->capture->shot.width = 0;
    collect(output);
}

void revoke_capture(struct Desktop* desktop) {
    cancel_region(desktop);
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) revoke_output(output);
}

void stop_capture(struct Desktop* desktop) {
    revoke_capture(desktop);
    if (desktop->capture_session.notify)
        wl_list_remove(&desktop->capture_session.link);
    finish_screenshots(desktop);
}

// Cycle through live grants in a compositor-owned prompt. The settings
// client can open the dialog but never sees the list or supplies a decision.
static int review(struct Desktop* desktop, struct Share* after);

static void reviewed(void* opaque, bool stop) {
    struct Share* s = opaque;
    if (stop)
        retire(s);
    else if (s && s->output->desktop->review_next)
        review(s->output->desktop, s);
}

static int review(struct Desktop* desktop, struct Share* after) {
    struct Output* output;
    struct Share *s, *first = NULL, *selected = NULL;
    size_t count = 0, index = 0;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->capture)
            continue;
        wl_list_for_each(s, &output->capture->sources, link) {
            if (s->grant < 0)
                continue;
            ++count;
            if (!first)
                first = s;
            if (!after && !selected) {
                selected = s;
                index = count;
            }
            if (after == s)
                after = NULL;
        }
    }
    if (!first)
        return review_prompt(desktop, "No active screen shares", reviewed, NULL) ? 0 : EBUSY;
    if (!selected) {
        selected = first;
        index = 1;
    }
    char* label = NULL;
    if (asprintf(&label, "%zu/%zu   Monitor %llu   %s   PID %d", index, count,
                 (unsigned long long)selected->output->id,
                 selected->id.flags ? "Stream" : "One frame", selected->id.pid) < 0)
        return ENOMEM;
    bool opened = review_prompt(desktop, label, reviewed, selected);
    free(label);
    return opened ? 0 : EBUSY;
}

int share_settings(struct Desktop* desktop) {
    return review(desktop, NULL);
}

int request_shot(struct Output* output, struct wlr_box pixels) {
    if (!output->native || !output->wlr)
        return ENOTSUP;
    struct wlr_box bounds = {0, 0, output->wlr->width, output->wlr->height};
    struct wlr_box clipped;
    if (!wlr_box_intersection(&clipped, &pixels, &bounds) || !wlr_box_equal(&pixels, &clipped))
        return EINVAL;
    if (output->desktop->saving)
        return EBUSY;
    struct Capture* c = get_capture(output);
    if (!c)
        return ENOMEM;
    if (c->shot.width)
        return EBUSY;
    wlr_log(WLR_DEBUG, "Request screenshot %dx%d", pixels.width, pixels.height);
    c->shot = pixels;
    wlr_output_schedule_frame(output->wlr);
    return 0;
}

static bool sample(struct Output* output, struct wlr_buffer* buffer, bool cursors) {
    uint32_t** pixels = &output->capture->pixels[cursors];
    if (!*pixels)
        *pixels = calloc((size_t)output->wlr->width * output->wlr->height, sizeof(uint32_t));
    return *pixels && native_read_pixels(output->native, buffer, *pixels);
}

static bool paint_cursors(struct Output* output, struct wlr_buffer* buffer) {
    struct wlr_render_pass* pass =
        wlr_renderer_begin_buffer_pass(output->desktop->renderer, buffer, NULL);
    if (!pass)
        return false;
    wlr_output_add_software_cursors_to_render_pass(output->wlr, pass, NULL);
    return wlr_render_pass_submit(pass);
}

bool commit_scene(struct Output* output) {
    struct Capture* c = output->capture;
    if (!wlr_scene_output_needs_frame(output->scene))
        return true;
    if (!c || output->desktop->prompt || output->desktop->region)
        return wlr_scene_output_commit(output->scene, NULL);
    c->submitted = true;
    c->taking = c->shot.width > 0;
    bool wanted[] = {c->taking, false};
    struct Share* s;
    wl_list_for_each(s, &c->sources, link) {
        if (s->grant < 0)
            continue;
        struct Stream* stream;
        wl_list_for_each(stream, &s->sessions, link) {
            struct wlr_ext_image_copy_capture_frame_v1* f = stream->session->frame;
            if (!f || !f->capturing)
                continue;
            if (!stream->sampled.notify)
                subscribe(&f->events.destroy, &stream->sampled, forget_frame);
            wanted[stream->cursors] = true;
        }
    }
    if (!wanted[0] && !wanted[1])
        return wlr_scene_output_commit(output->scene, NULL);

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    // Erase cursors left in an older swapchain image before sampling.
    if (wanted[0])
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
    // A direct client buffer has no compositor-owned readback target.
    // Require composition only for frames with a waiting consumer.
    wlr_output_lock_attach_render(output->wlr, true);
    bool ok = wanted[0] ? wlr_tunix_scene_without_cursors(output->scene, &state)
                        : wlr_scene_output_build_state(output->scene, &state, NULL);
    wlr_output_lock_attach_render(output->wlr, false);
    c->valid[0] = ok && wanted[0] && state.buffer && sample(output, state.buffer, false);
    if (ok && state.buffer && wanted[0])
        ok = paint_cursors(output, state.buffer);
    c->valid[1] = ok && wanted[1] && state.buffer && sample(output, state.buffer, true);
    if (ok)
        ok = wlr_output_commit_state(output->wlr, &state);
    wlr_output_state_finish(&state);
    if (!ok) {
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
        wlr_output_schedule_frame(output->wlr);
    }
    return ok;
}

void deliver_captures(struct Output* output) {
    struct Capture* c = output->capture;
    if (!c || !c->submitted)
        return;
    c->submitted = false;
    if (c->taking) {
        if (!c->valid[0] || !save_shot(output->desktop, c->pixels[0], output->wlr->width, c->shot,
                                       output->wlr->transform))
            wlr_log(WLR_ERROR, "Could not save screenshot");
        c->taking = false;
        c->shot.width = 0;
    }
    clock_gettime(CLOCK_MONOTONIC, &c->time);
    pixman_region32_t full;
    pixman_region32_init_rect(&full, 0, 0, output->wlr->width, output->wlr->height);
    struct wlr_ext_image_capture_source_v1_frame_event event = {.damage = &full};
    struct Share* s;
    wl_list_for_each(s, &c->sources, link) if (s->grant >= 0)
        wl_signal_emit_mutable(&s->base.events.frame, &event);
    pixman_region32_fini(&full);
    c->valid[0] = c->valid[1] = false;
    collect(output);
}
