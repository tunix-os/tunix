// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "tvvt-shell-v1-server.h"

// Only the private shell may create layer surfaces. Scope each opening to
// its output and serial too, so delayed surfaces cannot reopen a closed UI.
struct Launcher {
    struct Output* output;
    struct Panel* panel;
    struct wl_event_source* timeout;
    uint32_t serial;
    uint64_t started;
    struct wl_array pending;
};

struct PendingKey {
    struct wlr_keyboard_key_event key;
    struct wlr_keyboard_modifiers modifiers;
};

// Save samples until teardown. Serial output in an input callback can
// itself dominate the latency being measured.
struct Sample {
    uint64_t when;
    uint32_t serial;
    char event;
};

void trace_launcher(struct Desktop* desktop, char event) {
    struct Sample* sample = wl_array_add(&desktop->launcher_samples, sizeof(*sample));
    if (sample) {
        sample->when = probe_clock();
        sample->serial = desktop->launcher ? desktop->launcher->serial : 0;
        sample->event = event;
    }
}

void report_launcher(struct Desktop* desktop) {
    struct Sample* sample;
    wl_array_for_each(sample, &desktop->launcher_samples)
        fprintf(stderr, "WCLAUNCH %u %c %llu\n", sample->serial, sample->event,
                (unsigned long long)sample->when);
    wl_array_release(&desktop->launcher_samples);
}

static void release_launcher(struct Desktop* desktop) {
    struct Launcher* launcher = desktop->launcher;
    if (launcher->timeout)
        wl_event_source_remove(launcher->timeout);
    wl_array_release(&launcher->pending);
    free(launcher);
    desktop->launcher = NULL;
}

static void retire(struct Desktop* desktop, bool accepted) {
    struct Launcher* launcher = desktop->launcher;
    if (!launcher)
        return;
    if (desktop->trace_launcher)
        trace_launcher(desktop, accepted ? 'A' : 'X');
    if (desktop->launcher_owner)
        tvvt_shell_v1_send_launcher_closed(desktop->launcher_owner, launcher->serial, accepted);
    if (launcher->panel && launcher->panel->mapped)
        wlr_scene_node_set_enabled(&launcher->panel->scene->tree->node, false);
    release_launcher(desktop);
    if (desktop->running) {
        keyboard_focus(desktop, NULL);
        update_pointer(desktop, 0);
    }
}

void close_launcher(struct Desktop* desktop) {
    retire(desktop, false);
}

void launcher_output_lost(struct Output* output) {
    struct Desktop* desktop = output->desktop;
    if (desktop->launcher && desktop->launcher->output == output)
        close_launcher(desktop);
}

void subscribe_launcher(struct wl_client* client, struct wl_resource* resource, uint32_t enabled) {
    (void)client;
    struct Desktop* desktop = shell_desktop(resource);
    if (!enabled && desktop->launcher_owner == resource) {
        close_launcher(desktop);
        desktop->launcher_owner = NULL;
    } else if (enabled && !desktop->launcher_owner) {
        desktop->launcher_owner = resource;
    }
}

void finish_launcher(struct wl_client* client, struct wl_resource* resource, uint32_t serial,
                     uint32_t activate) {
    (void)client;
    struct Desktop* desktop = shell_desktop(resource);
    struct Launcher* opening = desktop->launcher;
    if (desktop->launcher_owner != resource || !opening || opening->serial != serial)
        return;

    // A worker may have completed a deferred Enter after the seat moved.
    // Commit once, on the Wayland thread, before the panel runs its action.
    struct Panel* panel = opening->panel;
    bool accepted = activate == 1 && panel && panel->mapped && desktop->running &&
                    !desktop->idle.parked && !desktop->idle.locking && !desktop->idle.blanked &&
                    desktop->input.seat->keyboard_state.focused_surface == panel->surface->surface;
    if (accepted)
        desktop->current = opening->output;
    retire(desktop, accepted);
}

// A broken panel must not hold input while waiting to map. Never send the
// withheld keystrokes to the underlying application or to a fallback shell.
static int expired(void* data) {
    struct Desktop* desktop = data;
    wlr_log(WLR_ERROR, "Launcher did not map on time");
    close_launcher(desktop);
    desktop->launcher_owner = NULL;
    return 0;
}

// A disabled scene receives no frame callbacks. Release a pending callback
// when requesting a fresh buffer, without repainting an idle popup or poking
// at a pointer to a wl_surface after its output has gone away.
static void allow_frame(struct Panel* panel) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_surface_send_frame_done(panel->surface->surface, &now);
}

void launcher_commit(struct Panel* panel) {
    struct Desktop* desktop = panel->output->desktop;
    struct Launcher* launcher = desktop->launcher;
    if (!launcher || panel->output != launcher->output)
        return;
    if (panel->surface->surface->current.committed & WLR_SURFACE_STATE_BUFFER) {
        if (desktop->trace_launcher)
            trace_launcher(desktop, 'B');
        panel->launcher_fresh = true;
    }
    if (!launcher->panel && panel->launcher_layer)
        allow_frame(panel);
}

bool open_launcher(struct Desktop* desktop, const char* name) {
    if (!desktop->launcher_owner)
        return start_prompt(desktop, "Run command       Enter to start     Esc to cancel", NULL,
                            NULL);
    if (desktop->launcher) {
        close_launcher(desktop);
        return true;
    }
    if (!prompt_available(desktop))
        return false;
    struct Output* target = desktop->current;
    if (*name) {
        target = NULL;
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            if (output->wlr && !strcmp(name, output->wlr->name)) {
                target = output;
                break;
            }
        }
        if (!target)
            return false;
    }
    if (!target || !target->wlr)
        return false;
    struct Launcher* launcher = calloc(1, sizeof(*launcher));
    if (!launcher)
        return false;
    launcher->started = probe_clock();
    launcher->output = target;
    launcher->serial = wl_display_next_serial(desktop->display);
    if (!launcher->serial)
        launcher->serial = wl_display_next_serial(desktop->display);
    wl_array_init(&launcher->pending);
    desktop->launcher = launcher;
    if (desktop->trace_launcher)
        trace_launcher(desktop, 'O');
    launcher->timeout =
        wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display), expired, desktop);
    if (!launcher->timeout || wl_event_source_timer_update(launcher->timeout, 2500) < 0) {
        release_launcher(desktop);
        return false;
    }

    finish_cycle(desktop);
    stop_transition(launcher->output);
    wlr_seat_keyboard_notify_clear_focus(desktop->input.seat);
    struct Panel* panel;
    wl_list_for_each(panel, &target->panels, link) {
        if (panel->launcher_layer) {
            panel->launcher_fresh = false;
            allow_frame(panel);
        }
    }
    tvvt_shell_v1_send_show_launcher(desktop->launcher_owner, launcher->serial,
                                     launcher->output->wlr->name);
    return true;
}

bool pending_launcher_key(struct Desktop* desktop, struct wlr_keyboard* device,
                          const struct wlr_keyboard_key_event* key) {
    struct Launcher* launcher = desktop->launcher;
    if (!launcher || launcher->panel)
        return false;
    struct PendingKey* entry = wl_array_add(&launcher->pending, sizeof(*entry));
    if (entry)
        *entry = (struct PendingKey){.key = *key, .modifiers = device->modifiers};
    else
        close_launcher(desktop);
    return true;
}

struct Panel* launcher_focus(struct Desktop* desktop) {
    return desktop->launcher ? desktop->launcher->panel : NULL;
}

static void present(struct Panel* panel) {
    struct Desktop* desktop = panel->output->desktop;
    struct Launcher* launcher = desktop->launcher;
    wlr_scene_node_set_enabled(&panel->scene->tree->node, true);
    wlr_scene_node_raise_to_top(&panel->scene->tree->node);
    launcher->panel = panel;
    if (desktop->trace_launcher)
        trace_launcher(desktop, 'M');
    wl_event_source_remove(launcher->timeout);
    launcher->timeout = NULL;
    struct wlr_seat* seat = desktop->input.seat;
    struct wlr_keyboard* keyboard = wlr_seat_get_keyboard(seat);
    if (keyboard) {
        // The queued presses below include keys still down. Start with an
        // empty set so none is reported twice, then restore live modifiers.
        wlr_seat_keyboard_notify_enter(seat, panel->surface->surface, NULL, 0,
                                       &keyboard->modifiers);
        struct PendingKey* entry;
        wl_array_for_each(entry, &launcher->pending) {
            wlr_seat_keyboard_notify_modifiers(seat, &entry->modifiers);
            wlr_seat_keyboard_notify_key(seat, entry->key.time_msec, entry->key.keycode,
                                         entry->key.state);
        }
        wlr_seat_keyboard_notify_modifiers(seat, &keyboard->modifiers);
    }
    wlr_log(WLR_DEBUG, "Launcher mapped serial=%u elapsed_us=%llu pending=%zu output=%s",
            launcher->serial, (unsigned long long)((probe_clock() - launcher->started) / 1000),
            launcher->pending.size / sizeof(struct PendingKey), panel->output->wlr->name);
    wl_array_release(&launcher->pending);
    wl_array_init(&launcher->pending);
}

static bool eligible(struct Panel* panel, struct Launcher* launcher, struct wl_resource* owner) {
    return launcher && owner && !launcher->panel && panel->mapped &&
           panel->output == launcher->output &&
           panel->surface->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY &&
           wl_resource_get_client(panel->surface->resource) == wl_resource_get_client(owner);
}

void map_launcher(struct Panel* panel) {
    struct Desktop* desktop = panel->output->desktop;
    struct Launcher* launcher = desktop->launcher;
    char name[sizeof("tvvt-launcher-4294967295")];
    snprintf(name, sizeof(name), "tvvt-launcher-%u", launcher ? launcher->serial : 0);
    if (!eligible(panel, launcher, desktop->launcher_owner) ||
        strcmp(name, panel->surface->namespace)) {
        wlr_scene_node_set_enabled(&panel->scene->tree->node, false);
        return;
    }
    panel->launcher_layer = launcher->serial;
    present(panel);
}

void resume_launcher(struct wl_client* client, struct wl_resource* resource, uint32_t serial,
                     uint32_t layer) {
    (void)client;
    struct Desktop* desktop = shell_desktop(resource);
    struct Launcher* launcher = desktop->launcher;
    if (!launcher || launcher->serial != serial || desktop->launcher_owner != resource ||
        launcher->panel || !layer)
        return;

    // Identify the retained surface within this live output. A closed
    // opening immediately loses input, even if Qt keeps its swapchain.
    struct Panel* panel;
    wl_list_for_each(panel, &launcher->output->panels, link) {
        if (panel->launcher_layer == layer && panel->launcher_fresh &&
            eligible(panel, launcher, resource)) {
            present(panel);
            update_pointer(desktop, 0);
            return;
        }
    }
    close_launcher(desktop);
}
