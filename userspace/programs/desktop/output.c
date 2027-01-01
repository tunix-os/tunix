// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

enum MonitorOrder monitor_order(const char* name) {
    if (!strcmp(name, "row"))
        return ROW;
    if (!strcmp(name, "row-reverse"))
        return ROW_REVERSE;
    if (!strcmp(name, "column"))
        return COLUMN;
    if (!strcmp(name, "column-reverse"))
        return COLUMN_REVERSE;
    return BAD_ORDER;
}

// XDG output positions and scene coordinates are signed logical pixels. Check
// the complete axis before publishing any changed origin. A pending mode or
// scale replaces the corresponding monitor's previous contribution.
static bool fits(struct Desktop* desktop, enum MonitorOrder order, struct wlr_output* replace,
                 int width, int height) {
    if (width < 0 || height < 0)
        return false;
    bool vertical = order == COLUMN || order == COLUMN_REVERSE;
    int extent = vertical ? height : width;
    struct wlr_output_layout_output* position;
    wl_list_for_each(position, &desktop->layout->outputs, link) {
        if (position->output == replace)
            continue;
        int w, h;
        wlr_output_effective_resolution(position->output, &w, &h);
        int span = vertical ? h : w;
        if (span < 0 || span > INT_MAX - extent)
            return false;
        extent += span;
    }
    return true;
}

// Keep the logical slot order through a temporary disconnect. Repositioning
// an existing layout member is allocation-free, but emits change synchronously.
// Do not recursively restart the walk from that notification.
static void update_layout(struct Desktop* desktop) {
    desktop->positioning = true;
    const bool vertical = desktop->order == COLUMN || desktop->order == COLUMN_REVERSE;
    const bool reverse = desktop->order == ROW_REVERSE || desktop->order == COLUMN_REVERSE;
    int offset = 0;
    struct wl_list* list = &desktop->outputs;
    for (struct wl_list* at = reverse ? list->prev : list->next; at != list;
         at = reverse ? at->prev : at->next) {
        struct Output* output = wl_container_of(at, output, link);
        if (!output->wlr || !output->scene)
            continue;
        struct wlr_output_layout_output* position =
            wlr_output_layout_get(desktop->layout, output->wlr);
        if (!position)
            continue;
        const int x = desktop->manual_layout ? output->layout_x : vertical ? 0 : offset;
        const int y = desktop->manual_layout ? output->layout_y : vertical ? offset : 0;
        if (position->x != x || position->y != y)
            wlr_output_layout_add(desktop->layout, output->wlr, x, y);
        // Modal UI is above all monitor roots in global scene coordinates.
        // Cancel it before an output moves out from under an armed prompt.
        if (output->root->node.x != x || output->root->node.y != y)
            cancel_prompt(desktop);
        wlr_scene_output_set_position(output->scene, x, y);
        wlr_scene_node_set_position(&output->root->node, x, y);
        int width, height;
        wlr_output_effective_resolution(output->wlr, &width, &height);
        if (!desktop->manual_layout)
            offset += vertical ? height : width;
    }
    desktop->positioning = false;
    // Moving a monitor changes the absolute X root coordinates, including
    // for windows on inactive workspaces. Native views stay output-local.
    if (desktop->xwayland) {
        struct View* view;
        wl_list_for_each(view, &desktop->views, link) {
            if (view->x11 && view->surface->mapped && view_output(view)->wlr)
                layout_view(view, true);
        }
        xwayland_workarea(desktop);
    }
}

static int reorder(struct Desktop* desktop, enum MonitorOrder order) {
    if (order == BAD_ORDER)
        return EINVAL;
    if (order == desktop->order && !desktop->manual_layout)
        return 0;
    if (!fits(desktop, order, NULL, 0, 0))
        return EOVERFLOW;
    end_grab(desktop);
    close_overview(desktop);
    cancel_region(desktop);
    desktop->manual_layout = false;
    desktop->order = order;
    update_layout(desktop);
    map_pointers(desktop);
    repick_pointer(desktop);
    announce_outputs(desktop);
    monitors_changed(desktop);
    return 0;
}

void layout_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct Desktop* desktop = wl_container_of(listener, desktop, layout_changed);
    if (desktop->positioning || desktop->placing)
        return;
    close_overview(desktop);
    if (!fits(desktop, desktop->order, NULL, 0, 0)) {
        // A backend changed its own geometry outside a user transaction.
        wlr_log(WLR_ERROR, "Display layout exceeds Wayland coordinates");
        wl_display_terminate(desktop->display);
        return;
    }
    update_layout(desktop);
}

void arrange(struct Output* output) {
    if (!output || !output->wlr)
        return;
    repick_pointer(output->desktop);
    struct Workspace* space = output->active;
    struct wlr_box bounds = {0};
    wlr_output_effective_resolution(output->wlr, &bounds.width, &bounds.height);
    output->bounds = bounds;
    update_shield(output);
    wlr_scene_rect_set_size(output->wallpaper, bounds.width, bounds.height);
    arrange_layers(output);
    xwayland_workarea(output->desktop);
    struct wlr_box usable = output->usable;
    if (output->terminal) {
        wlr_scene_node_set_position(&output->terminal->tree->node, usable.x, usable.y);
        if (output->terminal->toplevel->base->initialized &&
            (output->terminal->toplevel->scheduled.width != usable.width ||
             output->terminal->toplevel->scheduled.height != usable.height))
            wlr_xdg_toplevel_set_size(output->terminal->toplevel, usable.width, usable.height);
    }
    wlr_scene_rect_set_size(space->blank, bounds.width, bounds.height);
    wlr_scene_node_set_enabled(&space->fullscreen->node, space->full != NULL);
    if (space->binary) {
        reflow(space);
        return;
    }
    if (space->full)
        layout_view(space->full, true);
    struct wlr_scene_node* node;
    wl_list_for_each(node, &space->windows->children, link) {
        struct View* view = node->data;
        if (view && view_ready(view))
            layout_view(view, true);
    }
}

static void finish_frame(void* opaque) {
    struct Output* output = opaque;
    struct Desktop* desktop = output->desktop;
    if (desktop->draining)
        monitors_frame_retired(desktop);
    if (!output->wlr) {
        mirror_ready(output);
        return;
    }
    refresh_idle(desktop);
    prompt_visible(output);
    deliver_captures(output);
    struct FrameProbe* probe = &desktop->probe;
    if (output->native) {
        const struct NativeFrameTiming timing = native_frame_timing(output->native);
        if (timing.retired)
            desktop->last_frame_timing = timing;
        if (probe->awaiting == output && timing.retired) {
            probe->submitted.output = timing;
            probe->rows[probe->count++] = probe->submitted;
        }
        if (probe->awaiting == output)
            probe->awaiting = NULL;
    }
    struct timespec now;
    if (!clock_gettime(CLOCK_MONOTONIC, &now))
        wlr_scene_output_send_frame_done(output->scene, &now);
}

static void render_frame(struct Output* output) {
    struct Desktop* desktop = output->desktop;
    if (desktop->draining || !output->wlr ||
        (output->native && native_frame_pending(output->native)))
        return;

    struct FrameProbe* probe = &desktop->probe;
    // A frame retired while parking has no visible feedback after resume.
    if (probe->awaiting == output)
        probe->awaiting = NULL;
    const bool sample = !probe->awaiting && probe->target && view_output(probe->target) == output &&
                        probe->pending.uploaded && probe->count < probe->capacity;
    const uint64_t key_frame_start = desktop->key_forwards ? probe_clock() : 0;
    const uint64_t key_frame_cpu = key_frame_start ? clock_sample(CLOCK_THREAD_CPUTIME_ID) : 0;
    const bool delay_present =
        desktop->game_frame_delay && desktop->input.focus &&
        !strcmp(view_app_id(desktop->input.focus) ?: "", "org.tunix.GameLatency");
    if (output->native)
        native_begin_frame(output->native, sample || key_frame_start, delay_present);
    bool animation = animate(output);
    if (!commit_scene(output)) {
        wlr_log(WLR_ERROR, "Desktop frame submission failed");
        return;
    }
    if (animation)
        wlr_output_schedule_frame(output->wlr);
    prompt_submitted(output);
    const bool pending = output->native && native_frame_pending(output->native);
    if (sample && output->native && (pending || native_frame_timing(output->native).retired)) {
        probe->submitted = probe->pending;
        probe->awaiting = output;
        probe->target = NULL;
    }
    if (delay_present && !output->native) {
        const struct timespec delay = {.tv_nsec = 8000000};
        nanosleep(&delay, NULL);
    }
    if (key_frame_start) {
        desktop->last_frame_start = key_frame_start;
        desktop->last_frame_end = probe_clock();
        const uint64_t cpu_end = key_frame_cpu ? clock_sample(CLOCK_THREAD_CPUTIME_ID) : 0;
        desktop->last_frame_cpu = cpu_end >= key_frame_cpu ? cpu_end - key_frame_cpu : 0;
        desktop->last_frame_timing = native_frame_timing(output->native);
    }
    if (!pending && (!output->native || native_publish(output->native)))
        finish_frame(output);
}

// Nested backends inherit the host frame clock. A slower virtual monitor
// can defer its own opportunity without stalling the other scene outputs.
static int paced_frame(void* data) {
    struct Output* output = data;
    output->next_frame_ns = probe_clock() + 1000000000000ull / output->cadence;
    render_frame(output);
    return 0;
}

static void frame(struct wl_listener* listener, void* data) {
    (void)data;
    struct Output* output = wl_container_of(listener, output, frame);
    if (!output->wlr) {
        mirror_ready(output);
        return;
    }
    if (!output->pacer) {
        render_frame(output);
        return;
    }
    const uint64_t now = probe_clock();
    if (now < output->next_frame_ns &&
        !wl_event_source_timer_update(output->pacer,
                                      (output->next_frame_ns - now + 999999) / 1000000))
        return;
    paced_frame(output);
}

static void output_mode(struct wl_listener* listener, void* data) {
    struct Output* output = wl_container_of(listener, output, mode);
    struct wlr_output_event_request_state* request = data;
    if (output->wlr && !wlr_output_commit_state(output->wlr, request->state))
        wlr_log(WLR_ERROR, "Could not apply output change on %s", output->wlr->name);
}

static void output_committed(struct wl_listener* listener, void* data) {
    struct Output* output = wl_container_of(listener, output, committed);
    if (output->desktop->placing || !output->wlr)
        return;
    const struct wlr_output_event_commit* event = data;
    if (event->state->committed &
        (WLR_OUTPUT_STATE_MODE | WLR_OUTPUT_STATE_SCALE | WLR_OUTPUT_STATE_TRANSFORM)) {
        end_grab(output->desktop);
        close_overview(output->desktop);
        stop_transition(output);
        cancel_prompt(output->desktop);
        cancel_region(output->desktop);
        revoke_output(output);
        arrange(output);
        if (output->scene)
            wlr_damage_ring_add_whole(&output->scene->damage_ring);
        wlr_output_schedule_frame(output->wlr);
        announce_outputs(output->desktop);
        monitors_changed(output->desktop);
    }
    if (output->scene && output->wlr->enabled &&
        (event->state->committed & WLR_OUTPUT_STATE_ENABLED)) {
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
        wlr_output_schedule_frame(output->wlr);
    }
}

void collect_output(struct Output* output) {
    if (connector(output) || output->active || output->terminal_child.pid > 0 ||
        output->terminal_child.connection || output->terminal)
        return;
    if (output->terminal_retry)
        wl_event_source_remove(output->terminal_retry);
    wl_list_remove(&output->link);
    wlr_scene_node_destroy(&output->root->node);
    free(output);
}

// Scene outputs and their backend listeners die with the connector. A PTY
// can outlive that connector. Keep its logical slot until reattachment or
// retirement. With no surviving display, park all workspaces in the last slot.
static void disconnect_output(struct wl_listener* listener, void* data) {
    (void)data;
    struct Output* output = wl_container_of(listener, output, destroy);
    launcher_output_lost(output);
    close_overview(output->desktop);
    stop_transition(output);
    cancel_prompt(output->desktop);
    cancel_region(output->desktop);
    revoke_output(output);
    struct Desktop* desktop = output->desktop;
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->mode.link);
    wl_list_remove(&output->committed.link);
    wl_list_remove(&output->destroy.link);
    if (output->pacer) {
        wl_event_source_remove(output->pacer);
        output->pacer = NULL;
    }
    if (output->group) {
        wlr_ext_workspace_group_handle_v1_destroy(output->group);
        output->group = NULL;
    }
    connector(output)->data = NULL;
    output->wlr = output->standby = NULL;
    if (output->mirror) {
        output->mirror = output->mirror_waiting = false;
        desktop->has_mirrors = false;
        struct Output* peer;
        wl_list_for_each(peer, &desktop->outputs, link)
            desktop->has_mirrors |= peer->mirror;
    }
    if (desktop->primary == output)
        desktop->primary = NULL;
    desktop->manual_layout = false;
    output->scene = NULL;
    if (desktop->probe.awaiting == output)
        desktop->probe.awaiting = NULL;
    if (!desktop->running)
        return;

    end_grab(desktop);
    map_pointers(desktop);
    monitors_changed(desktop);
    wlr_scene_node_set_enabled(&output->root->node, false);
    struct Panel *panel, *next;
    wl_list_for_each_safe(panel, next, &output->panels, link)
        wlr_layer_surface_v1_destroy(panel->surface);
    struct Output* target;
    wl_list_for_each(target, &desktop->outputs, link) {
        if (!target->wlr)
            continue;
        if (!desktop->primary)
            desktop->primary = target;
        if (output->active)
            migrate_spaces(output, target);
        collect_output(output);
        announce_outputs(desktop);
        return;
    }
    // With no monitors left there will be no frame completion to recheck
    // inhibitors. A hidden client must not delay automatic session locking.
    refresh_idle(desktop);
    focus_view(desktop, NULL);
    wlr_seat_pointer_notify_clear_focus(desktop->input.seat);
    announce_outputs(desktop);
}

bool add_output(struct Desktop* desktop, struct wlr_output* wlr, struct NativeDesktop* native,
                int width, int height, uint32_t cadence, struct Output* reuse) {
    if (wl_list_length(&desktop->scene->outputs) >= scene_output_capacity ||
        (!reuse && desktop->last_output == UINT64_MAX))
        return false;
    if (!wlr || !wlr_output_init_render(wlr, native ? native_allocator(native) : desktop->allocator,
                                        desktop->renderer))
        return false;
    close_overview(desktop);
    struct Output* output = reuse ? reuse : calloc(1, sizeof(*output));
    if (!output)
        return false;
    output->desktop = desktop;
    desktop->manual_layout = false;
    output->wlr = wlr;
    output->native = native;
    if (!reuse) {
        output->id = ++desktop->last_output;
        output->terminal_child.pid = -1;
        wl_list_init(&output->spaces);
        wl_list_init(&output->panels);
        output->root = wlr_scene_tree_create(&desktop->scene->tree);
        if (!output->root)
            goto fail;
        const float night[] = {0.045f, 0.065f, 0.105f, 1.0f};
        output->wallpaper = wlr_scene_rect_create(output->root, 1, 1, night);
        if (!output->wallpaper)
            goto fail;
        for (int i = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND; i <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
             ++i) {
            output->planes[i] = wlr_scene_tree_create(output->root);
            if (!output->planes[i])
                goto fail;
            if (i == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
                output->background = wlr_scene_tree_create(output->root);
                if (!output->background)
                    goto fail;
            } else if (i == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) {
                output->stack = wlr_scene_tree_create(output->root);
                if (!output->stack)
                    goto fail;
            }
        }
        const float black[] = {0, 0, 0, 1};
        output->shield = wlr_scene_rect_create(output->root, 1, 1, black);
        if (!output->shield)
            goto fail;
        wlr_scene_node_set_enabled(&output->shield->node, false);
    }
    if (!output->active && !(output->active = new_workspace(output)))
        goto fail;
    output->group = wlr_ext_workspace_group_handle_v1_create(
        desktop->spaces, EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
    if (!output->group)
        goto fail;
    output->group->data = output;
    output->cadence = cadence;
    output->next_frame_ns = 0;
    if (cadence) {
        output->pacer = wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display),
                                                paced_frame, output);
        if (!output->pacer)
            goto fail;
    }
    if (!native) {
        wlr_wl_output_set_title(wlr, "TVVT desktop");
        wlr_wl_output_set_app_id(wlr, "tvvt-wc");
    }
    // The native backend checks immutable import eligibility in output_test.
    // wlroots will compose whenever a software cursor is visible.
    wlr_output_lock_software_cursors(wlr, true);
    struct wlr_output_state mode;
    wlr_output_state_init(&mode);
    wlr_output_state_set_enabled(&mode, true);
    if (!native)
        wlr_output_state_set_custom_mode(&mode, width, height, 0);
    const bool enabled = native ? native_enable(native) : wlr_output_commit_state(wlr, &mode);
    wlr_output_state_finish(&mode);
    if (!enabled)
        goto fail;
    int logical_w, logical_h;
    wlr_output_effective_resolution(wlr, &logical_w, &logical_h);
    if (!fits(desktop, desktop->order, NULL, logical_w, logical_h) ||
        !wlr_output_layout_add(desktop->layout, wlr, 0, 0))
        goto fail;
    output->scene = wlr_scene_output_create(desktop->scene, wlr);
    if (!output->scene) {
        wlr_output_layout_remove(desktop->layout, wlr);
        goto fail;
    }
    wlr->data = output;
    wlr_ext_workspace_group_handle_v1_output_enter(output->group, wlr);
    wlr_scene_node_set_enabled(&output->active->windows->node, true);
    schedule_spaces(desktop);
    if (!reuse)
        wl_list_insert(desktop->outputs.prev, &output->link);
    wlr_scene_node_set_enabled(&output->root->node, true);
    if (!desktop->primary)
        desktop->primary = output;
    if (!desktop->current || !desktop->current->wlr) {
        struct Output* parked = desktop->current;
        if (parked && parked != output && parked->active) {
            migrate_spaces(parked, output);
            collect_output(parked);
        }
        desktop->current = output;
    }
    if (reuse && desktop->current == output && !desktop->input.focus)
        restore_focus(output, NULL);
    struct View* view;
    wl_list_for_each(view, &desktop->views, link) if (view->task && view_output(view) == output)
        wlr_foreign_toplevel_handle_v1_output_enter(view->task, wlr);
    subscribe(&wlr->events.destroy, &output->destroy, disconnect_output);
    subscribe(&wlr->events.frame, &output->frame, frame);
    subscribe(&wlr->events.request_state, &output->mode, output_mode);
    subscribe(&wlr->events.commit, &output->committed, output_committed);
    if (native)
        native_on_retired(native, finish_frame, output);
    update_layout(desktop);
    map_pointers(desktop);
    arrange(output);
    wlr_log(WLR_DEBUG, "Monitor %s logical=%dx%d origin=%d,%d refresh=%d mHz", wlr->name,
            output->bounds.width, output->bounds.height, output->root->node.x, output->root->node.y,
            wlr->refresh);
    refresh_terminal(output);
    announce_outputs(desktop);
    monitors_changed(desktop);
    return true;
fail:
    if (output->group) {
        wlr_ext_workspace_group_handle_v1_destroy(output->group);
        output->group = NULL;
    }
    if (output->pacer) {
        wl_event_source_remove(output->pacer);
        output->pacer = NULL;
    }
    if (reuse) {
        output->wlr = NULL;
        return false;
    }
    if (output->active)
        destroy_workspace(output->active);
    if (output->root)
        wlr_scene_node_destroy(&output->root->node);
    free(output);
    return false;
}

int attach_virtual(struct Desktop* desktop, struct Output* reuse, int width, int height,
                   uint32_t cadence) {
    if (desktop->native)
        return EACCES;
    if (reuse && connector(reuse))
        return EBUSY;
    // A single wl_shm pool and all logical origins must fit signed wire fields.
    if (width <= 0 || height <= 0 || width > INT_MAX / 4 / height || cadence > INT_MAX)
        return EINVAL;
    if (!fits(desktop, desktop->order, NULL, width, height))
        return EOVERFLOW;
    if (!reuse && desktop->current && !desktop->current->wlr)
        reuse = desktop->current;
    struct wlr_output* wlr = wlr_wl_output_create(desktop->backend);
    if (!wlr)
        return ENOMEM;
    if (!add_output(desktop, wlr, NULL, width, height, cadence, reuse)) {
        wlr_output_destroy(wlr);
        return EIO;
    }
    return 0;
}

void finish_outputs(struct Desktop* desktop) {
    struct Output *output, *next;
    wl_list_for_each_safe(output, next, &desktop->outputs, link) {
        struct Workspace *space, *other;
        wl_list_for_each_safe(space, other, &output->spaces, link) {
            destroy_workspace(space);
        }
        if (output->terminal_retry)
            wl_event_source_remove(output->terminal_retry);
        wl_list_remove(&output->link);
        free(output);
    }
}

// wlroots composes the transform into rendering and damage. The provider
// continues to own a buffer in its original scanout dimensions and stride.
int configure_output(struct Output* output, uint32_t scale120, uint32_t transform) {
    if (!output || !output->wlr)
        return ENODEV;
    if (!scale120 || transform > WL_OUTPUT_TRANSFORM_FLIPPED_270)
        return EINVAL;
    struct wlr_output* wlr = output->wlr;
    uint32_t width = (transform & 1) ? wlr->height : wlr->width;
    uint32_t height = (transform & 1) ? wlr->width : wlr->height;
    uint64_t logical_w = (uint64_t)width * 120 / scale120;
    uint64_t logical_h = (uint64_t)height * 120 / scale120;
    // Retain room for a complete title bar and the trusted prompt.
    if (logical_w < 120 || logical_h < 100 || logical_w > INT_MAX || logical_h > INT_MAX)
        return ERANGE;
    if (!fits(output->desktop, output->desktop->order, wlr, logical_w, logical_h))
        return EOVERFLOW;
    struct wlr_output_state next;
    wlr_output_state_init(&next);
    wlr_output_state_set_scale(&next, (float)scale120 / 120);
    wlr_output_state_set_transform(&next, transform);
    output->desktop->manual_layout = false;
    bool ok = wlr_output_commit_state(wlr, &next);
    wlr_output_state_finish(&next);
    return ok ? 0 : EIO;
}

int output_action(struct Desktop* desktop, const char* name, const char* arg) {
    if (!strcmp(name, "monitor-layout"))
        return reorder(desktop, monitor_order(arg));
    struct Output* output = desktop->current;
    if (!output || !output->wlr)
        return ENODEV;
    if (!*arg || strspn(arg, "0123456789") != strlen(arg))
        return EINVAL;
    unsigned long n = strtoul(arg, NULL, 10);
    if (!strcmp(name, "scale")) {
        if (!n || n > UINT32_MAX / 120)
            return EINVAL;
        return configure_output(output, (n * 120 + 50) / 100, output->wlr->transform);
    }
    if (n % 90 || n >= 360)
        return EINVAL;
    return configure_output(output, output->wlr->scale * 120 + .5f, n / 90);
}

struct Output* connected_output(struct Desktop* desktop, uint64_t id) {
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link)
        if (output->id == id && connector(output))
            return output;
    return NULL;
}

// A mirror or a disabled connector must disappear from the logical layout,
// including wl_output globals and layer surfaces. The old workspace tree and
// PTY stay alive through preview so Escape can restore them in place.
static void hide_output(struct Output* output) {
    if (!output->wlr)
        return;
    struct Desktop* desktop = output->desktop;
    launcher_output_lost(output);
    struct View* view;
    wl_list_for_each(view, &desktop->views, link)
        if (view->task && view_output(view) == output)
            wlr_foreign_toplevel_handle_v1_output_leave(view->task, output->wlr);
    output->standby = output->wlr;
    output->wlr = NULL;
    wlr_scene_node_set_enabled(&output->root->node, false);
    struct Panel *panel, *next;
    wl_list_for_each_safe(panel, next, &output->panels, link)
        wlr_layer_surface_v1_destroy(panel->surface);
    wlr_ext_workspace_group_handle_v1_destroy(output->group);
    output->group = NULL;
    wlr_scene_output_destroy(output->scene);
    output->scene = NULL;
    wlr_output_layout_remove(desktop->layout, output->standby);
}

static bool show_output(struct Output* output) {
    if (output->wlr)
        return true;
    struct Desktop* desktop = output->desktop;
    if (!output->active && !(output->active = new_workspace(output)))
        return false;
    output->group = wlr_ext_workspace_group_handle_v1_create(
        desktop->spaces, EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
    if (!output->group)
        return false;
    output->group->data = output;
    if (!wlr_output_layout_add(desktop->layout, output->standby, output->layout_x,
                               output->layout_y))
        goto fail;
    output->scene = wlr_scene_output_create(desktop->scene, output->standby);
    if (!output->scene) {
        wlr_output_layout_remove(desktop->layout, output->standby);
        goto fail;
    }
    output->wlr = output->standby;
    output->standby = NULL;
    wlr_ext_workspace_group_handle_v1_output_enter(output->group, output->wlr);
    wlr_scene_node_set_enabled(&output->active->windows->node, true);
    wlr_scene_node_set_enabled(&output->root->node, true);
    struct View* view;
    wl_list_for_each(view, &desktop->views, link)
        if (view->task && view_output(view) == output)
            wlr_foreign_toplevel_handle_v1_output_enter(view->task, output->wlr);
    return true;
fail:
    wlr_ext_workspace_group_handle_v1_destroy(output->group);
    output->group = NULL;
    return false;
}

void retire_hidden_spaces(struct Desktop* desktop) {
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link)
        if (output->standby && output->active)
            migrate_spaces(output, desktop->primary);
    schedule_spaces(desktop);
}

// A mirror has no independent scene, so it cannot deliver even the first
// frame after its source disappears. Establish a new primary before the
// seat waits for that frame. This only publishes an already enabled lease.
bool promote_survivor(struct Desktop* desktop) {
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->standby || !output->standby->enabled)
            continue;
        desktop->placing = true;
        bool ok = show_output(output);
        desktop->placing = false;
        if (!ok)
            return false;
        output->mirror = output->mirror_waiting = false;
        desktop->has_mirrors = false;
        struct Output* peer;
        wl_list_for_each(peer, &desktop->outputs, link)
            desktop->has_mirrors |= peer->mirror;
        desktop->primary = output;
        desktop->manual_layout = false;
        struct Output* parked = desktop->current;
        if (parked && parked != output && !connector(parked) && parked->active) {
            migrate_spaces(parked, output);
            collect_output(parked);
        }
        desktop->current = output;
        update_layout(desktop);
        map_pointers(desktop);
        arrange(output);
        restore_focus(output, NULL);
        refresh_terminal(output);
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
        wlr_output_schedule_frame(output->wlr);
        schedule_spaces(desktop);
        announce_outputs(desktop);
        wlr_log(WLR_INFO, "Promoted surviving display %s", output->wlr->name);
        break;
    }
    return true;
}

static int apply_output(struct Output* output, const struct MonitorChoice* choice) {
    if (!output)
        return ESTALE;
    struct wlr_output* wlr = connector(output);
    if (output->native) {
        int error = native_select_mode(output->native, &choice->mode, choice->role != MONITOR_OFF);
        if (error)
            return error;
    }
    if (choice->role != MONITOR_OFF) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_scale(&state, (float)choice->scale120 / 120);
        wlr_output_state_set_transform(&state, choice->transform);
        bool ok = wlr_output_commit_state(wlr, &state);
        wlr_output_state_finish(&state);
        if (!ok)
            return EIO;
    }
    output->layout_x = choice->x;
    output->layout_y = choice->y;
    output->mirror = choice->role == MONITOR_MIRROR;
    output->mirror_waiting = false;
    return 0;
}

// Called only after validation and retirement. No Wayland requests or
// presentation callbacks can interleave. Keep the existing logical outputs
// intact while opening the new modes, then publish the new scene together.
// On any failure the caller drains submitted frames and restores its snapshot.
int install_layout(struct Desktop* desktop, const struct MonitorLayout* layout) {
    end_grab(desktop);
    close_overview(desktop);
    close_launcher(desktop);
    cancel_region(desktop);
    revoke_capture(desktop);
    desktop->placing = true;
    struct Output *output, *primary = NULL;
    bool mirrors = false;
    int error = 0;
    wl_list_for_each(output, &desktop->outputs, link)
        stop_transition(output);
    for (size_t i = 0; i < layout->count; ++i) {
        const struct MonitorChoice* choice = &layout->heads[i];
        output = connected_output(desktop, choice->id);
        error = apply_output(output, choice);
        if (error)
            goto out;
        if (choice->role == MONITOR_PRIMARY)
            primary = output;
        mirrors |= output->mirror;
    }
    if (!primary) {
        error = ESTALE;
        goto out;
    }
    for (size_t i = 0; i < layout->count; ++i) {
        const struct MonitorChoice* choice = &layout->heads[i];
        output = connected_output(desktop, choice->id);
        if (!monitor_extended(choice))
            hide_output(output);
    }
    for (size_t i = 0; i < layout->count; ++i) {
        const struct MonitorChoice* choice = &layout->heads[i];
        output = connected_output(desktop, choice->id);
        if (monitor_extended(choice) && !show_output(output)) {
            error = ENOMEM;
            goto out;
        }
    }
    bool focus_lost = !desktop->current || !desktop->current->wlr;
    if (focus_lost) {
        focus_view(desktop, NULL);
        desktop->current = primary;
    }
    desktop->primary = primary;
    monitors_reference_changed(desktop);
    desktop->manual_layout = true;
    desktop->has_mirrors = mirrors;
    desktop->x11_native = layout->x11_native;
    update_layout(desktop);
    map_pointers(desktop);
    struct wlr_cursor* cursor = desktop->input.cursor;
    wlr_cursor_warp_closest(cursor, NULL, cursor->x, cursor->y);
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->wlr)
            continue;
        arrange(output);
        wlr_log(WLR_DEBUG, "Placed %s logical=%dx%d origin=%d,%d scale=%u/120%s", output->wlr->name,
                output->bounds.width, output->bounds.height, output->root->node.x,
                output->root->node.y, (unsigned)(output->wlr->scale * 120 + .5f),
                output == primary ? " primary" : "");
        refresh_terminal(output);
        wlr_damage_ring_add_whole(&output->scene->damage_ring);
        wlr_output_schedule_frame(output->wlr);
    }
    if (focus_lost)
        restore_focus(primary, NULL);
    repick_pointer(desktop);
    schedule_spaces(desktop);
    announce_outputs(desktop);
out:
    desktop->placing = false;
    return error;
}
