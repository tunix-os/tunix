// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "native_internal.h"
#include "native_topology.h"
#include <drm_fourcc.h>

bool native_open_lease(struct NativeDesktop* native, int scope) {
    const uint64_t previous = native->metadata.output;
    const uint64_t provider = native->metadata.provider;
    native->had_frame = false;
    if (native->configured && native->connector != TU_DISPLAY_CONNECTED_OUTPUT) {
        int selected = tunix_display_begin_mode(scope, native->connector, &native->metadata,
                                                native->accelerated ? &native->gpu : NULL,
                                                native->accelerated ? NULL : &native->pool,
                                                native->accelerated ? NULL : &native->lease);
        if (!selected) {
            native->width = native->metadata.width;
            native->height = native->metadata.height;
            return true;
        }
        // A VT switch can span a replacement. Only the ordinary enrollment
        // path may follow a new inventory; never replay its old timing.
        if (errno != ESTALE)
            return false;
    }
    native->configured = false;
    int error =
        native->accelerated
            ? tunix_display_begin_gpu_output(scope, native->connector, &native->gpu,
                                             &native->metadata)
            : tunix_display_pool_begin(scope, native->connector, &native->metadata, &native->pool);
    if (!native->accelerated && error && errno == ENOTSUP)
        error =
            tunix_display_begin_output(scope, native->connector, &native->lease, &native->metadata);
    if (error)
        return false;
    if (provider &&
        (provider != native->metadata.provider || previous != native->metadata.output)) {
        errno = ESTALE;
        return false;
    }
    native->advertised = native->metadata;
    native->width = native->accelerated ? native->gpu.width
                    : native->pool      ? native->metadata.width
                                        : native->lease.width;
    native->height = native->accelerated ? native->gpu.height
                     : native->pool      ? native->metadata.height
                                         : native->lease.height;
    if (native->accelerated && native->accel &&
        !accel_supports(native->accel, native->gpu.provider, native->metadata.import_layouts)) {
        errno = ESTALE;
        return false;
    }
    if (!native->width || !native->height || native->width > INT_MAX / 4 ||
        native->height > INT_MAX || native->lease.stride > INT_MAX) {
        errno = EOVERFLOW;
        return false;
    }
    return true;
}

static void name_output(struct NativeDesktop* head) {
    char name[64];
    snprintf(name, sizeof(name), "TUNIX-%llu-%llu", (unsigned long long)head->metadata.provider,
             (unsigned long long)head->metadata.output);
    wlr_output_set_name(&head->output, name);
}

static bool start_head(struct NativeDesktop* head, int scope) {
    if (!head->frame_timer ||
        !wlr_drm_format_set_add(&head->formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR) ||
        !wlr_drm_format_set_add(&head->formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID) ||
        !native_open_lease(head, scope))
        return false;
    name_output(head);
    return native_start_presenter(head);
}

// A previous core can still run the revised desktop on its primary head.
#pragma weak tunix_display_snapshot

bool native_start_seat(struct NativeDesktop* seat, int scope) {
    if (!start_head(seat, scope))
        return false;
    // Older drivers only nominate one connector. Never infer permission to
    // activate a second output from EDID, enumeration order or a GPU model.
    if (!seat->metadata.revision || !tunix_display_snapshot)
        return true;
    struct tunix_display_inventory* snapshot = tunix_display_snapshot(scope);
    if (!snapshot || snapshot->provider != seat->metadata.provider) {
        free(snapshot);
        return false;
    }
    const struct tunix_display_connector* outputs = (const void*)(snapshot + 1);
    struct NativeDesktop* last = seat;
    bool ready = true;
    for (unsigned i = 0; i < snapshot->count; ++i) {
        const unsigned flags = outputs[i].enabled;
        // The bootstrap selector is not a connector ordinal. Resolve the
        // policy nomination even on a provider without hotplug events.
        if (flags & TU_DISPLAY_SEAT_OUTPUT)
            seat->connector = i;
        if (!(flags & TU_DISPLAY_SEAT_MEMBER) ||
            (flags & (TU_DISPLAY_SEAT_OUTPUT | TU_DISPLAY_DETACHED)))
            continue;
        struct NativeDesktop* head =
            native_allocate_head(seat->display, seat, seat->accelerated, i);
        if (!head || !start_head(head, scope) ||
            head->metadata.provider != seat->metadata.provider ||
            head->metadata.revision != seat->metadata.revision ||
            (seat->accelerated && head->gpu.provider != seat->gpu.provider)) {
            if (head)
                native_stop(head);
            ready = false;
            break;
        }
        last->next = head;
        last = head;
    }
    free(snapshot);
    return ready;
}

void native_on_output(struct NativeDesktop* seat, bool (*attach)(void*, struct NativeDesktop*),
                      void* context) {
    seat->attach = attach;
    seat->attach_context = context;
}

void native_stop_monitor(struct NativeDesktop* seat) {
    if (seat->monitor_source)
        wl_event_source_remove(seat->monitor_source);
    seat->monitor_source = NULL;
    if (seat->monitor >= 0)
        close(seat->monitor);
    seat->monitor = -1;
    seat->synchronizing = false;
    seat->notice = (struct tunix_display_notice){0};
    free(seat->topology);
    seat->topology = NULL;
}

// Read a complete revision before touching the current layout. The driver
// pins this revision from notification through acknowledgment. Mode zero
// need not be the active timing.
static bool read_target(struct NativeDesktop* seat, struct NativeTarget* target,
                        const struct tunix_display_connector* connector, unsigned index,
                        uint64_t revision) {
    if (!(connector->enabled & 1) || !(connector->enabled & TU_DISPLAY_HAS_METADATA) ||
        !connector->width || !connector->height || connector->width > INT_MAX / 4 ||
        connector->height > INT_MAX)
        return false;
    struct tunix_display_query query = {TU_DISPLAY_QUERY_METADATA, index,   0, 0,
                                        seat->metadata.provider,   revision};
    struct tunix_display_metadata* mode = &target->mode;
    do {
        if (tunix_display_query_output(seat->scope, &query, mode) ||
            !(mode->flags & TU_DISPLAY_CONNECTED))
            return false;
        if (mode->flags & TU_DISPLAY_CURRENT_MODE) {
            target->connector = index;
            return mode->width == connector->width && mode->height == connector->height;
        }
    } while (++query.mode < mode->modes);
    return false;
}

static struct NativeTopology* read_targets(struct NativeDesktop* seat, uint64_t revision) {
    struct tunix_display_inventory* packet = tunix_display_snapshot(seat->scope);
    if (!packet || packet->provider != seat->metadata.provider) {
        free(packet);
        return NULL;
    }
    const struct tunix_display_connector* connectors = (const void*)(packet + 1);
    struct NativeTopology* snapshot =
        calloc(1, sizeof(*snapshot) + (size_t)packet->count * sizeof(struct NativeTarget));
    bool valid = snapshot != NULL, primary = false;
    for (unsigned i = 0; valid && i < packet->count; ++i) {
        unsigned flags = connectors[i].enabled;
        bool bootstrap = flags & TU_DISPLAY_SEAT_OUTPUT;
        if (!bootstrap && (!(flags & TU_DISPLAY_SEAT_MEMBER) || (flags & TU_DISPLAY_DETACHED)))
            continue;
        struct NativeTarget* target = &snapshot->targets[snapshot->count];
        if (!read_target(seat, target, &connectors[i], i, revision) || (bootstrap && primary) ||
            bootstrap != (target->mode.output == seat->metadata.output)) {
            valid = false;
            break;
        }
        primary |= bootstrap;
        if (!(flags & TU_DISPLAY_DETACHED))
            ++snapshot->count;
    }
    free(packet);
    if (!valid || !primary || !index_targets(snapshot)) {
        free(snapshot);
        return NULL;
    }
    return snapshot;
}

static bool held(const struct NativeDesktop* head) {
    return head->pool || head->lease.lease || head->gpu.fd >= 0;
}

static bool prepare_target(struct NativeDesktop* seat, struct NativeTarget* target,
                           struct NativeDesktop** last) {
    struct NativeDesktop* head = target->head;
    bool attach = !head || head->detached;
    if (!head) {
        head = native_allocate_head(seat->display, seat, seat->accelerated, target->connector);
        if (!head || !start_head(head, seat->scope)) {
            if (head)
                native_stop(head);
            return false;
        }
        head->accel = seat->accel;
        (*last)->next = head;
        *last = head;
    } else {
        head->connector = target->connector;
        if (!same_target(&head->advertised, &target->mode))
            head->configured = false;
        if (!attach && head->disabled) {
            head->advertised = head->metadata = target->mode;
            head->configured = false;
            return !held(head) || native_park(head);
        }
        if (held(head)) {
            if (head->enabled) {
                head->metadata.revision = head->advertised.revision = target->mode.revision;
                return true;
            }
        } else if (!native_open_lease(head, seat->scope)) {
            return false;
        }
    }
    if (head->metadata.revision != seat->notice.revision ||
        !same_target(&head->advertised, &target->mode) ||
        (head->accelerated &&
         !accel_supports(seat->accel, head->gpu.provider, head->metadata.import_layouts)))
        return false;
    if (attach) {
        head->detached = false;
        return seat->attach(seat->attach_context, head);
    }
    if (!native_enable(head))
        return false;
    wlr_log(WLR_DEBUG, "Resized %s to %ux%u", head->output.name, head->width, head->height);
    return true;
}

// Add replacements before withdrawing the last surviving output, so a
// monitor swap moves complete workspace trees in a single main-loop turn.
// Unaffected heads continue to present during retirement.
bool native_apply_topology(struct NativeDesktop* seat) {
    if (seat->asleep || seat->sleep_requested || seat->park_pending)
        return true;
    struct NativeTopology* snapshot = seat->topology;
    bool waiting = false;
    struct NativeDesktop* last = seat;
    for (struct NativeDesktop* head = seat; head; head = head->next) {
        last = head;
        struct NativeTarget* target = find_target(snapshot, head->metadata.output);
        if (target) {
            if (target->head && target->head != head)
                return false;
            target->head = head;
        }
        if (held(head) && (!target || !same_target(&head->advertised, &target->mode))) {
            if (!native_suspend_output(head))
                return false;
            waiting |= native_frame_pending(head);
        }
    }
    if (waiting)
        return true;
    // "Off" applies to a layout, never to the only way back into a
    // desktop. If hotplug removed every enabled display (possibly while
    // locked), reacquire one survivor before waiting for first presents.
    // Prefer the policy's bootstrap connector when it is still present.
    struct NativeDesktop* fallback = NULL;
    for (unsigned i = 0; i < snapshot->count; ++i) {
        struct NativeDesktop* head = snapshot->targets[i].head;
        if (!head || head->detached || !head->disabled) {
            fallback = NULL;
            break;
        }
        if (!fallback || head == seat)
            fallback = head;
    }
    if (fallback)
        fallback->disabled = fallback->configured = false;
    for (struct NativeDesktop* head = seat; head; head = head->next)
        if (held(head) && !head->enabled) {
            struct NativeTarget* target = find_target(snapshot, head->metadata.output);
            if ((!target || !same_target(&head->advertised, &target->mode)) && !native_park(head))
                return false;
        }
    for (unsigned i = 0; i < snapshot->count; ++i)
        if (!prepare_target(seat, &snapshot->targets[i], &last))
            return false;

    for (struct NativeDesktop* head = seat; head; head = head->next) {
        if (head->detached || find_target(snapshot, head->metadata.output))
            continue;
        wlr_log(WLR_DEBUG, "Disconnected %s", head->output.name);
        head->disabled = head->configured = false;
        head->detached = true;
        head->retired = NULL;
        head->retire_context = NULL;
        // Dispose of globals, focus, capture grants and layout listeners.
        // Keep the logical output identity and its terminal for replug.
        wlr_output_destroy(&head->output);
        native_init_output(head, wl_display_get_event_loop(head->display));
        name_output(head);
    }
    free(snapshot);
    seat->topology = NULL;
    seat->synchronizing = false;
    if (seat->inventory_changed)
        seat->inventory_changed(seat->attach_context);
    return send(seat->monitor, &seat->notice, sizeof(seat->notice), MSG_DONTWAIT | MSG_NOSIGNAL) ==
               sizeof(seat->notice) &&
           native_publish(seat);
}

static int monitor_event(int fd, uint32_t mask, void* opaque) {
    struct NativeDesktop* seat = opaque;
    struct tunix_display_notice notice;
    const ssize_t count = recv(fd, &notice, sizeof(notice), MSG_DONTWAIT | MSG_TRUNC);
    if (count < 0 && (errno == EINTR || (errno == EAGAIN && !(mask & WL_EVENT_HANGUP))))
        return 0;
    if (count != sizeof(notice) || notice.version != TU_DISPLAY_WATCH_OUTPUTS || notice.error ||
        !notice.revision || seat->topology || notice.revision < seat->metadata.revision ||
        notice.revision <= seat->notice.revision) {
        native_fail(seat);
        return 0;
    }
    seat->topology = read_targets(seat, notice.revision);
    seat->notice = notice;
    if (!seat->topology || !native_apply_topology(seat))
        native_fail(seat);
    return 0;
}

#pragma weak tunix_display_watch_outputs

bool native_start_monitor(struct NativeDesktop* seat) {
    if (seat->monitor >= 0 || !(seat->metadata.flags & TU_DISPLAY_REPORTS_CHANGES) ||
        !tunix_display_watch_outputs || !tunix_display_snapshot)
        return true;
    seat->monitor =
        tunix_display_watch_outputs(seat->scope, seat->metadata.provider, seat->metadata.revision);
    if (seat->monitor < 0)
        return false;
    seat->monitor_source =
        wl_event_loop_add_fd(wl_display_get_event_loop(seat->display), seat->monitor,
                             WL_EVENT_READABLE, monitor_event, seat);
    return seat->monitor_source != NULL;
}

void native_on_inventory(struct NativeDesktop* seat, void (*changed)(void*)) {
    seat->inventory_changed = changed;
}

bool native_configuration_ready(const struct NativeDesktop* head) {
    const struct NativeDesktop* seat = head->seat;
    return seat->ready && seat->scope >= 0 && !seat->topology && !seat->park_pending &&
           !seat->sleep_requested && !seat->asleep && !head->detached;
}

bool native_preview(struct NativeDesktop* seat, bool active) {
    // Opening the old mode again on rollback isn't proof that its first
    // frame made it to the screen. Disarm from the presentation callback.
    seat->ending_preview = !active && !seat->park_pending && !native_scanouts_presented(seat);
    if (seat->ending_preview)
        return true;
    return send(seat->control, active ? "b" : "c", 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1;
}

const struct tunix_display_metadata* native_current_mode(struct NativeDesktop* head) {
    return &head->metadata;
}

int native_query_mode(struct NativeDesktop* head, unsigned ordinal,
                      struct tunix_display_metadata* out) {
    if (!native_configuration_ready(head))
        return EBUSY;
    if (!(head->advertised.flags & TU_DISPLAY_DESKTOP_MODES)) {
        if (ordinal)
            return ENOENT;
        *out = head->metadata;
        out->modes = 1;
        return 0;
    }
    const struct tunix_display_query request = {
        TU_DISPLAY_QUERY_METADATA, head->connector,          ordinal, 0,
        head->advertised.provider, head->advertised.revision};
    if (tunix_display_query_output(head->seat->scope, &request, out))
        return errno;
    return out->output == head->advertised.output && (out->flags & TU_DISPLAY_CONNECTED) ? 0
                                                                                         : ESTALE;
}

int native_test_mode(struct NativeDesktop* head, const struct tunix_display_metadata* mode,
                     struct tunix_display_sink* sink) {
    if (!native_configuration_ready(head))
        return EBUSY;
    if (head->advertised.revision != mode->revision || head->advertised.output != mode->output ||
        head->advertised.provider != mode->provider)
        return ESTALE;
    if (!(head->advertised.flags & TU_DISPLAY_DESKTOP_MODES))
        return same_target(mode, &head->metadata) ? 0 : ENOTSUP;
    return tunix_display_test_mode(head->seat->scope, head->connector, mode, head->accelerated,
                                   sink)
               ? errno
               : 0;
}

int native_select_mode(struct NativeDesktop* head, const struct tunix_display_metadata* mode,
                       bool enabled) {
    if (!native_configuration_ready(head))
        return EBUSY;
    if (enabled && held(head) && head->enabled && same_target(mode, &head->metadata))
        return 0;
    if (!enabled && !(mode->flags & TU_DISPLAY_RETIRE_BLANKS))
        return ENOTSUP;
    if (native_frame_pending(head))
        return EBUSY;
    if (held(head) && !native_park(head)) {
        native_fail(head); // No proof that the old hardware readers retired.
        return EIO;
    }
    head->metadata = *mode;
    head->configured = !same_target(mode, &head->advertised);
    head->disabled = !enabled;
    if (!enabled)
        return 0;
    if (!native_open_lease(head, head->seat->scope))
        return errno ?: EIO;
    if (!same_target(mode, &head->metadata) || head->metadata.revision != mode->revision)
        return ESTALE;
    return native_enable(head) ? 0 : EIO;
}
