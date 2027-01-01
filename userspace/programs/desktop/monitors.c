// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "monitor_inventory.h"
#include "tvvt-display-v1-server.h"

enum Phase { STABLE, ASK, INSTALL, CONFIRM, ROLLBACK, RESTORE };

enum { preview_seconds = 15 };

struct DisplayClient {
    struct wl_list link;
    struct wl_resource* resource;
    struct MonitorManager* manager;
    uint32_t serial;
    int error;
    bool waiting;
    struct MonitorLayout* draft;
    bool* staged;
};

// One writer per desktop. The client supplies a proposal only. Consent,
// the recovery snapshot, the deadline and the final save belong to TVVT.
struct MonitorManager {
    struct Desktop* desktop;
    struct wl_global* global;
    struct wl_list clients;
    struct wl_event_source *timer, *identify;
    struct wlr_scene_tree* labels;
    // Only one copy of the timing lists per revision, regardless of the
    // number of readers. Staging changes never mutates this inventory.
    struct MonitorInventory inventory;
    struct DisplayClient* owner;
    struct MonitorLayout *prior, *next;
    struct wlr_surface* requester;
    struct wl_listener unmap, destroy;
    uint64_t deadline;
    uint32_t serial;
    enum Phase phase;
    int failure;
    bool armed, restore;
};

static void arm(struct MonitorManager* manager, int ms) {
    if (wl_event_source_timer_update(manager->timer, ms))
        wl_display_terminate(manager->desktop->display);
}

static int clear_labels(void* data) {
    struct MonitorManager* manager = data;
    if (manager->labels)
        wlr_scene_node_destroy(&manager->labels->node);
    manager->labels = NULL;
    return 0;
}

static void discard(struct DisplayClient* client) {
    free(client->draft);
    free(client->staged);
    client->draft = NULL;
    client->staged = NULL;
    client->serial = 0;
}

static void send_reference(struct DisplayClient* client) {
    const struct Desktop* desktop = client->manager->desktop;
    const struct Output* primary = desktop->primary;
    const char* name = primary && primary->wlr ? primary->wlr->name : "";
    tvvt_display_manager_v1_send_reference(client->resource, name, desktop->x11_scale120);
}

void monitors_reference_changed(struct Desktop* desktop) {
    if (!desktop->monitors)
        return;
    struct DisplayClient* client;
    wl_list_for_each(client, &desktop->monitors->clients, link)
        send_reference(client);
}

static void invalidate(struct MonitorManager* manager) {
    monitors_reference_changed(manager->desktop);
    release_monitors(&manager->inventory);
    if (!++manager->serial)
        ++manager->serial;
    clear_labels(manager);
    struct DisplayClient* client;
    wl_list_for_each(client, &manager->clients, link) {
        if (!client->serial && !client->waiting)
            continue;
        client->waiting = false;
        discard(client);
        tvvt_display_manager_v1_send_changed(client->resource);
    }
}

static void result(struct MonitorManager* manager, unsigned status, int error) {
    if (manager->owner)
        tvvt_display_manager_v1_send_result(manager->owner->resource, status, error);
}

// A frame request may already have been consumed while a transaction was
// draining. Make sure abandoning it cannot leave an output without a clock.
static void resume_frames(struct Desktop* desktop) {
    if (!desktop->draining)
        return;
    desktop->draining = false;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link)
        if (output->wlr)
            wlr_output_schedule_frame(output->wlr);
}

static void disarm(struct MonitorManager* manager) {
    if (manager->armed && !native_preview(manager->desktop->native, false))
        wl_display_terminate(manager->desktop->display);
    manager->armed = false;
}

static void detach_surface(struct MonitorManager* manager) {
    if (!manager->unmap.notify)
        return;
    wl_list_remove(&manager->unmap.link);
    wl_list_remove(&manager->destroy.link);
    manager->requester = NULL;
    manager->unmap.notify = manager->destroy.notify = NULL;
}

static void finish(struct MonitorManager* manager, unsigned status, int error) {
    struct Desktop* desktop = manager->desktop;
    arm(manager, 0);
    disarm(manager);
    // Disabling the display with Settings on it can temporarily park its
    // workspace. Once it has moved or returned, show that same window.
    if (manager->requester && (manager->phase == ROLLBACK || manager->phase == CONFIRM) &&
        !desktop->idle.parked && !desktop->idle.locking) {
        struct View* view;
        wl_list_for_each(view, &desktop->views, link) {
            if (view->surface == manager->requester && view_output(view)->wlr) {
                focus_view(desktop, view);
                break;
            }
        }
    }
    detach_surface(manager);
    resume_frames(desktop);
    if (status == TVVT_DISPLAY_MANAGER_V1_STATUS_SAVED ||
        status == TVVT_DISPLAY_MANAGER_V1_STATUS_TEMPORARY) {
        struct MonitorChoice* primary = monitor_primary(manager->next);
        desktop->x11_preference = manager->next->x11_native ? primary->scale120 : 120;
    }
    result(manager, status, error);
    free(manager->next);
    free(manager->prior);
    manager->next = manager->prior = NULL;
    manager->owner = NULL;
    manager->phase = STABLE;
    manager->failure = 0;
    invalidate(manager);
    if (manager->restore)
        arm(manager, 1);
}

void cancel_monitor_preview(struct Desktop* desktop) {
    struct MonitorManager* manager = desktop->monitors;
    if (!manager)
        return;
    clear_labels(manager);
    if (manager->phase == STABLE || manager->phase == ROLLBACK)
        return;
    dismiss_prompt(desktop, manager);
    if (manager->phase == CONFIRM) {
        manager->phase = ROLLBACK;
        arm(manager, 1);
    } else {
        finish(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_REVERTED, 0);
    }
}

void monitors_changed(struct Desktop* desktop) {
    if (!desktop->monitors || desktop->placing)
        return;
    cancel_monitor_preview(desktop);
    invalidate(desktop->monitors);
}

// An idle blank can retain its display scope and yield no inventory event
// at wake. A parked VT, in contrast, must publish its first frame before a
// new configuration is possible. In both cases keep a pending rollback,
// but don't let it prevent parking or the first frame on resume.
void monitors_power(struct Desktop* desktop, bool visible) {
    struct MonitorManager* manager = desktop->monitors;
    if (!manager)
        return;
    if (!visible) {
        cancel_monitor_preview(desktop);
        arm(manager, 0);
        disarm(manager);
        resume_frames(desktop);
    } else {
        invalidate(manager);
        arm(manager, 1);
    }
}

// Hotplug, bootstrap and seat resume coalesce here. Never issue synchronous
// driver queries inside the provider notification callback, before its ACK.
void inventory_changed(void* data) {
    struct Desktop* desktop = data;
    struct MonitorManager* manager = desktop->monitors;
    if (!manager)
        return;
    if (!desktop->primary && !promote_survivor(desktop)) {
        wlr_log(WLR_ERROR, "Could not restore the surviving display");
        wl_display_terminate(desktop->display);
        return;
    }
    monitors_changed(desktop);
    manager->restore = true;
    arm(manager, 1);
}

static void unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct MonitorManager* manager = wl_container_of(listener, manager, unmap);
    // Hardware rollback can outlive the wl_surface that requested it.
    // Drop both listeners synchronously, even if rollback is already queued.
    detach_surface(manager);
    cancel_monitor_preview(manager->desktop);
}

static void surface_destroyed(struct wl_listener* listener, void* data) {
    (void)data;
    struct MonitorManager* manager = wl_container_of(listener, manager, destroy);
    detach_surface(manager);
    cancel_monitor_preview(manager->desktop);
}

static bool ready(struct Desktop* desktop) {
    if (desktop->idle.blanked || desktop->idle.locking || desktop->idle.parked)
        return false;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link)
        if (connector(output) && output->native && !native_configuration_ready(output->native))
            return false;
    return true;
}

static void keep(void* data, bool accepted) {
    struct MonitorManager* manager = data;
    struct Desktop* desktop = manager->desktop;
    if (!accepted || !manager->owner || !ready(desktop) ||
        !native_scanouts_presented(desktop->native) || probe_clock() >= manager->deadline ||
        test_monitors(desktop, manager->next)) {
        cancel_monitor_preview(desktop);
        return;
    }
    retire_hidden_spaces(desktop);
    int error = monitor_save(manager->next);
    wlr_log(WLR_INFO, "Display layout confirmed (%zu connectors, persistence=%d)",
            manager->next->count, error);
    finish(manager,
           error ? TVVT_DISPLAY_MANAGER_V1_STATUS_TEMPORARY : TVVT_DISPLAY_MANAGER_V1_STATUS_SAVED,
           error);
}

static void consent(void* data, bool accepted) {
    struct MonitorManager* manager = data;
    if (!accepted || !manager->owner) {
        cancel_monitor_preview(manager->desktop);
        return;
    }
    manager->phase = INSTALL;
    arm(manager, 1);
}

// Unplugging the last enabled screen must not strand a desktop on a
// disabled or mirrored survivor. The safe layout always uses current
// provider geometry, with a single edge-connected row and no stored IDs.
static int automatic(struct MonitorLayout* layout) {
    int x = 0;
    for (size_t i = 0; i < layout->count; ++i) {
        struct MonitorChoice* head = &layout->heads[i];
        head->role = i ? MONITOR_EXTEND : MONITOR_PRIMARY;
        head->scale120 = 120;
        head->transform = 0;
        head->x = x;
        head->y = 0;
        int w, h;
        if (!monitor_logical_size(head, &w, &h) || w > INT_MAX - x)
            return ERANGE;
        x += w;
    }
    return 0;
}

static bool matches_layout(const struct MonitorLayout* live, const struct MonitorLayout* next) {
    if (live->count != next->count || live->x11_native != next->x11_native)
        return false;
    for (size_t i = 0; i < live->count; ++i) {
        const struct MonitorChoice* a = &live->heads[i];
        const struct MonitorChoice* b = &next->heads[i];
        if (a->id != b->id || a->role != b->role || a->mode.timing != b->mode.timing ||
            a->mode.width != b->mode.width || a->mode.height != b->mode.height || a->x != b->x ||
            a->y != b->y || a->transform != b->transform || a->scale120 != b->scale120)
            return false;
    }
    return true;
}

static void restore(struct MonitorManager* manager) {
    struct Desktop* desktop = manager->desktop;
    struct MonitorInventory live = {0};
    int error = read_monitors(desktop, &live);
    if (error) {
        if (error != ENODEV)
            wlr_log(WLR_ERROR, "Could not read monitor inventory (%d)", error);
        return;
    }
    struct MonitorLayout* next = monitor_layout_copy(live.layout);
    if (!next)
        goto out;
    error = monitor_load(next);
    if (!error)
        error = resolve_monitors(desktop, &live, next);
    if (!error)
        error = test_monitors(desktop, next);
    if (error) {
        if (error != ENOENT && error != ENOTSUP)
            wlr_log(WLR_INFO, "Ignoring unavailable display settings (%d)", error);
        if (monitor_primary(live.layout) && !monitor_validate(live.layout))
            goto out;
        free(next);
        next = monitor_layout_copy(live.layout);
        if (!next || automatic(next) || test_monitors(desktop, next))
            goto out;
    }
    if (matches_layout(live.layout, next))
        goto out;
    manager->prior = monitor_layout_copy(live.layout);
    if (manager->prior) {
        manager->next = next;
        next = NULL;
        manager->phase = RESTORE;
    }
out:
    if (manager->phase == STABLE) {
        struct MonitorChoice* primary = monitor_primary(live.layout);
        desktop->x11_preference = primary && live.layout->x11_native ? primary->scale120 : 120;
    }
    free(next);
    release_monitors(&live);
}

// A rollback may span an inventory revision. Re-resolve user choices only
// on the same identified sinks. Never retarget a stale mode to a new sink.
static int recover(struct MonitorManager* manager) {
    struct Desktop* desktop = manager->desktop;
    int error = test_monitors(desktop, manager->prior);
    if (!error)
        return install_layout(desktop, manager->prior);
    struct MonitorInventory live = {0};
    error = read_monitors(desktop, &live);
    if (error)
        return error;
    struct MonitorLayout* prior = manager->prior;
    bool same = live.layout->count == prior->count;
    for (size_t i = 0; same && i < prior->count; ++i) {
        const struct MonitorChoice *a = &live.layout->heads[i], *b = &prior->heads[i];
        same = a->id == b->id && a->sink.identity == b->sink.identity &&
               a->sink.connector == b->sink.connector && (a->sink.identity || a->sink.connector);
    }
    if (!same || resolve_monitors(desktop, &live, prior) || test_monitors(desktop, prior)) {
        prior = live.layout;
        error = automatic(prior);
        if (!error)
            error = test_monitors(desktop, prior);
    }
    if (!error)
        error = install_layout(desktop, prior);
    release_monitors(&live);
    return error;
}

void monitors_frame_retired(struct Desktop* desktop) {
    // The current callback still owns a pointer to the retiring output.
    // Defer reconfiguration and coalesce completions from multiple heads.
    arm(desktop->monitors, 1);
}

// Stop accepting new presents only while crossing a configuration boundary.
// A busy head keeps its lease until its normal retirement callback, even if
// the requesting application exits. Lost acknowledgments are handled by
// display-srv, which can withdraw a stalled compositor's display connections.
static int advance(void* data) {
    struct MonitorManager* manager = data;
    struct Desktop* desktop = manager->desktop;
    if (!ready(desktop)) {
        resume_frames(desktop);
        return 0; // Resume, replug or wake will schedule another attempt.
    }
    if (manager->phase == STABLE && manager->restore) {
        manager->restore = false;
        restore(manager);
    }
    if (manager->phase == STABLE || manager->phase == ASK)
        return 0;
    if (manager->phase == CONFIRM) {
        uint64_t now = probe_clock();
        if (now >= manager->deadline ||
            !monitor_countdown(desktop, manager,
                               (manager->deadline - now + 999999999) / 1000000000))
            cancel_monitor_preview(desktop);
        else
            arm(manager, 1000);
        return 0;
    }
    if (!manager->armed && desktop->native) {
        if (!native_preview(desktop->native, true)) {
            finish(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED, EIO);
            return 0;
        }
        manager->armed = true;
    }
    desktop->draining = true;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (connector(output) && output->native && native_frame_pending(output->native))
            return 0; // finish_frame resumes us. Never poll for a GPU fence.
    }
    resume_frames(desktop);
    if (manager->phase == ROLLBACK) {
        int error = recover(manager);
        if (!error)
            retire_hidden_spaces(desktop);
        else if (error != ENODEV) {
            wlr_log(WLR_ERROR, "Could not recover presentation leases (%d)", error);
            wl_display_terminate(desktop->display);
        }
        wlr_log(WLR_INFO, "Display layout rolled back (error=%d)", manager->failure);
        finish(manager,
               manager->failure ? TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED
                                : TVVT_DISPLAY_MANAGER_V1_STATUS_REVERTED,
               manager->failure);
        return 0;
    }
    int error = test_monitors(desktop, manager->next);
    if (error) {
        finish(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED, error);
        return 0;
    }
    struct Output* current = desktop->current;
    error = install_layout(desktop, manager->next);
    if (!error && manager->phase == RESTORE) {
        // A saved mirror/off configuration may hide the one display on
        // which the user kept working while the primary was unplugged.
        // Move that workspace back into view, even though install_layout
        // already placed keyboard focus on a surviving output.
        struct Workspace* active = current && current->standby ? current->active : NULL;
        retire_hidden_spaces(desktop);
        if (active)
            select_workspace(active);
        // On login the first attached connector may not be the preferred
        // one. Don't steal focus from an application during a later replug.
        if (desktop->current != desktop->primary && !desktop->input.focus &&
            !desktop->input.layer_focus) {
            desktop->current = desktop->primary;
            restore_focus(desktop->primary, NULL);
        }
        wlr_log(WLR_INFO, "Restored display layout (%zu connectors)", manager->next->count);
        finish(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_SAVED, 0);
        return 0;
    }
    if (error || !monitor_prompt(desktop, preview_seconds, keep, manager)) {
        manager->failure = error ?: EBUSY;
        manager->phase = ROLLBACK;
        arm(manager, 1);
        return 0;
    }
    manager->deadline = probe_clock() + preview_seconds * 1000000000ull;
    manager->phase = CONFIRM;
    result(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_PREVIEW, 0);
    wlr_log(WLR_INFO, "Display preview active (%zu connectors)", manager->next->count);
    arm(manager, 1000);
    return 0;
}

static void snapshot(struct wl_client* caller, struct wl_resource* resource) {
    (void)caller;
    struct DisplayClient* client = wl_resource_get_user_data(resource);
    struct MonitorManager* manager = client->manager;
    struct Desktop* desktop = manager->desktop;
    discard(client);
    client->error = 0;
    if (manager->phase != STABLE || !ready(desktop))
        client->error = EBUSY;
    else if (!manager->inventory.layout) {
        client->error = read_monitors(desktop, &manager->inventory);
        if (!client->error) {
            client->error = read_monitor_modes(desktop, &manager->inventory);
            if (client->error)
                release_monitors(&manager->inventory);
        }
    }
    if (!client->error) {
        client->draft = monitor_layout_copy(manager->inventory.layout);
        client->staged = calloc(manager->inventory.layout->count, sizeof(bool));
        if (!client->draft || !client->staged) {
            discard(client);
            client->error = ENOMEM;
        }
    }
    client->waiting = client->error == EBUSY || client->error == ENODEV || client->error == ESTALE;
    const struct MonitorLayout* layout = client->draft;
    if (layout) {
        client->serial = manager->serial;
        for (size_t i = 0; i < layout->count; ++i) {
            const struct MonitorChoice* h = &layout->heads[i];
            struct Output* output = connected_output(desktop, h->id);
            unsigned flags = h->mode.flags & TU_DISPLAY_RETIRE_BLANKS
                                 ? TVVT_DISPLAY_MANAGER_V1_FEATURES_DISABLE
                                 : 0;
            if (h->sink.identity || h->sink.connector)
                flags |= TVVT_DISPLAY_MANAGER_V1_FEATURES_PERSISTENT;
            tvvt_display_manager_v1_send_head(
                resource, i, connector(output)->name, h->role, h->x, h->y, h->scale120,
                h->transform, flags, h->mode.physical_width_mm, h->mode.physical_height_mm);
            struct MonitorModes* modes = &manager->inventory.modes[i];
            for (size_t m = 0; m < modes->count; ++m) {
                const struct tunix_display_metadata* mode = &modes->items[m];
                unsigned bits = mode->flags & TU_DISPLAY_CUSTOM_MODE
                                    ? TVVT_DISPLAY_MANAGER_V1_MODE_FLAGS_CUSTOM
                                    : 0;
                if (mode->flags & TU_DISPLAY_PREFERRED_MODE)
                    bits |= TVVT_DISPLAY_MANAGER_V1_MODE_FLAGS_PREFERRED;
                tvvt_display_manager_v1_send_mode(resource, i, m, mode->width, mode->height,
                                                  mode->refresh_mhz, bits);
            }
        }
    }
    tvvt_display_manager_v1_send_done(resource, client->serial, client->error, desktop->x11_native);
}

static bool focused(struct wl_client* caller, struct MonitorManager* manager) {
    struct wlr_seat_keyboard_state* keyboard = &manager->desktop->input.seat->keyboard_state;
    return manager->phase == STABLE && keyboard->focused_surface &&
           keyboard->focused_surface->mapped && keyboard->focused_client &&
           keyboard->focused_client->client == caller;
}

static void identify(struct wl_client* caller, struct wl_resource* resource, uint32_t serial) {
    struct DisplayClient* client = wl_resource_get_user_data(resource);
    struct MonitorManager* manager = client->manager;
    struct Desktop* desktop = manager->desktop;
    if (!serial || serial != client->serial || !focused(caller, manager) ||
        !prompt_available(desktop))
        return;
    clear_labels(manager);
    manager->labels = wlr_scene_tree_create(&desktop->scene->tree);
    if (!manager->labels)
        return;
    for (size_t i = 0; i < client->draft->count; ++i) {
        struct Output* output = connected_output(desktop, client->draft->heads[i].id);
        if (!output || !output->wlr)
            continue;
        struct wlr_scene_tree* label = wlr_scene_tree_create(manager->labels);
        const float black[] = {.025f, .035f, .055f, .95f};
        int width = output->bounds.width < 256 ? output->bounds.width : 256;
        if (!label || !wlr_scene_rect_create(label, width, 64, black))
            break;
        struct wlr_scene_buffer* text = wlr_scene_buffer_create(label, NULL);
        char line[80];
        snprintf(line, sizeof(line), "%zu    %d x %d    %u%%", i + 1, output->wlr->width,
                 output->wlr->height, (unsigned)(output->wlr->scale * 100 + .5f));
        if (!text || !label_buffer(output, text, line, 0xffffff, width - 16, 48, CLIP_LABEL))
            break;
        wlr_scene_node_set_position(&text->node, 8, 8);
        wlr_scene_node_set_position(&label->node,
                                    output->root->node.x + (output->bounds.width - width) / 2,
                                    output->root->node.y + (output->bounds.height - 64) / 2);
    }
    if (wl_event_source_timer_update(manager->identify, 2500))
        clear_labels(manager);
}

static void stage(struct wl_client* caller, struct wl_resource* resource, uint32_t index,
                  uint32_t mode, uint32_t width, uint32_t height, uint32_t role, int32_t x,
                  int32_t y, uint32_t scale, uint32_t transform) {
    (void)caller;
    struct DisplayClient* client = wl_resource_get_user_data(resource);
    const struct MonitorModes* modes = client->manager->inventory.modes;
    if (!client->serial || client->error)
        return;
    if (index >= client->draft->count || mode >= modes[index].count || client->staged[index] ||
        role > MONITOR_MIRROR) {
        client->error = EINVAL;
        return;
    }
    struct MonitorChoice* h = &client->draft->heads[index];
    h->mode = modes[index].items[mode];
    if (width != h->mode.width || height != h->mode.height) {
        if (!(h->mode.flags & TU_DISPLAY_CUSTOM_MODE)) {
            client->error = ENOTSUP;
            return;
        }
        h->mode.width = width;
        h->mode.height = height;
        h->mode.flags &= ~TU_DISPLAY_PREFERRED_MODE;
    }
    h->role = role;
    h->scale120 = scale;
    h->transform = transform;
    h->x = x;
    h->y = y;
    client->staged[index] = true;
}

static void apply(struct wl_client* caller, struct wl_resource* resource, uint32_t serial,
                  uint32_t x11) {
    struct DisplayClient* client = wl_resource_get_user_data(resource);
    struct MonitorManager* manager = client->manager;
    struct Desktop* desktop = manager->desktop;
    int error = client->error;
    if (!serial || serial != client->serial || serial != manager->serial)
        error = ESTALE;
    else if (!focused(caller, manager))
        error = EACCES;
    else if (x11 > TVVT_DISPLAY_MANAGER_V1_X11_POLICY_APPLICATIONS)
        error = EINVAL;
    else if (!prompt_available(desktop) || !ready(desktop))
        error = EBUSY;
    struct MonitorLayout* next = client->draft;
    if (!error) {
        next->x11_native = x11;
        for (size_t i = 0; i < next->count; ++i)
            if (!client->staged[i])
                error = EINVAL;
    }
    if (!error)
        error = test_monitors(desktop, next);
    if (!error && !(manager->prior = monitor_layout_copy(manager->inventory.layout)))
        error = ENOMEM;
    if (error) {
        tvvt_display_manager_v1_send_result(resource, TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED, error);
        return;
    }
    manager->next = next;
    client->draft = NULL;
    discard(client);
    client->waiting = true;
    manager->owner = client;
    manager->phase = ASK;
    clear_labels(manager);
    struct wlr_surface* surface = desktop->input.seat->keyboard_state.focused_surface;
    manager->requester = surface;
    subscribe(&surface->events.unmap, &manager->unmap, unmap);
    subscribe(&surface->events.destroy, &manager->destroy, surface_destroyed);
    if (!monitor_prompt(desktop, 0, consent, manager)) {
        finish(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_FAILED, EBUSY);
        return;
    }
    result(manager, TVVT_DISPLAY_MANAGER_V1_STATUS_REQUESTED, 0);
}

static void release(struct wl_resource* resource) {
    struct DisplayClient* client = wl_resource_get_user_data(resource);
    struct MonitorManager* manager = client->manager;
    wl_list_remove(&client->link);
    if (manager->owner == client) {
        manager->owner = NULL;
        cancel_monitor_preview(manager->desktop);
    }
    discard(client);
    free(client);
}

static void destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void bind_manager(struct wl_client* caller, void* data, uint32_t version, uint32_t id) {
    static const struct tvvt_display_manager_v1_interface implementation = {
        .snapshot = snapshot,
        .stage = stage,
        .apply = apply,
        .identify = identify,
        .destroy = destroy,
    };
    struct DisplayClient* client = calloc(1, sizeof(*client));
    if (!client || !(client->resource = wl_resource_create(
                         caller, &tvvt_display_manager_v1_interface, version, id))) {
        free(client);
        wl_client_post_no_memory(caller);
        return;
    }
    client->manager = data;
    wl_list_insert(&client->manager->clients, &client->link);
    wl_resource_set_implementation(client->resource, &implementation, client, release);
    send_reference(client);
}

void stop_monitors(struct Desktop* desktop) {
    struct MonitorManager* manager = desktop->monitors;
    if (!manager)
        return;
    desktop->draining = false;
    desktop->monitors = NULL;
    if (manager->global)
        wl_global_destroy(manager->global);
    if (manager->timer)
        wl_event_source_remove(manager->timer);
    if (manager->identify)
        wl_event_source_remove(manager->identify);
    clear_labels(manager);
    dismiss_prompt(desktop, manager);
    detach_surface(manager);
    struct DisplayClient *client, *next;
    wl_list_for_each_safe(client, next, &manager->clients, link)
        wl_resource_destroy(client->resource);
    release_monitors(&manager->inventory);
    free(manager->prior);
    free(manager->next);
    free(manager);
}

bool start_monitors(struct Desktop* desktop) {
    struct MonitorManager* manager = calloc(1, sizeof(*manager));
    if (!manager)
        return false;
    struct wl_event_loop* loop = wl_display_get_event_loop(desktop->display);
    manager->desktop = desktop;
    desktop->monitors = manager;
    wl_list_init(&manager->clients);
    manager->serial = 1;
    manager->timer = wl_event_loop_add_timer(loop, advance, manager);
    manager->identify = wl_event_loop_add_timer(loop, clear_labels, manager);
    manager->global = wl_global_create(desktop->display, &tvvt_display_manager_v1_interface, 1,
                                       manager, bind_manager);
    return manager->timer && manager->identify && manager->global;
}
