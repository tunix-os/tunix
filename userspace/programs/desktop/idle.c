// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Seat policy runs on the Wayland thread. display-srv owns the lock across
// compositor teardown. Only its private connection can report a resume.
#include "desktop.h"
#include <tunix/seat.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_session_lock_v1.h>

void update_shield(struct Output* output) {
    const struct Idle* idle = &output->desktop->idle;
    wlr_scene_rect_set_size(output->shield, output->bounds.width, output->bounds.height);
    wlr_scene_node_set_enabled(&output->shield->node, idle->blanked || idle->locking);
}

static void blank(struct Desktop* desktop, bool enabled) {
    struct Idle* idle = &desktop->idle;
    if (enabled) {
        close_launcher(desktop);
        close_overview(desktop);
        monitors_power(desktop, false);
        cancel_prompt(desktop);
        revoke_capture(desktop);
    }
    idle->blanked = enabled;
    // Unknown providers keep their lease and repaint a black scene. A
    // supported provider can stop scanning, leaving the seat able to wake.
    if (desktop->native && !idle->locking && !idle->parked)
        native_power(desktop->native, !enabled);
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) if (output->wlr) {
        if (enabled)
            stop_transition(output);
        update_shield(output);
    }
    if (enabled)
        wlr_cursor_unset_image(desktop->input.cursor);
    else {
        monitors_power(desktop, true);
        wlr_cursor_set_xcursor(desktop->input.cursor, desktop->input.theme, "default");
        update_pointer(desktop, 0);
    }
}

static void end_interactions(struct Desktop* desktop) {
    struct Input* input = &desktop->input;
    close_launcher(desktop);
    close_overview(desktop);
    cancel_prompt(desktop);
    revoke_capture(desktop);
    if (desktop->xwayland)
        wlr_xwayland_drag_cancel(desktop->xwayland);
    end_grab(desktop);
    input->grab_button = 0;
    finish_cycle(desktop);
    if (wlr_seat_keyboard_has_grab(input->seat))
        wlr_seat_keyboard_end_grab(input->seat);
    if (wlr_seat_pointer_has_grab(input->seat))
        wlr_seat_pointer_end_grab(input->seat);
    wlr_seat_keyboard_clear_focus(input->seat);
    wlr_seat_pointer_clear_focus(input->seat);
}

// Keep a single pending deadline. Normal activity moves the timestamp, so
// typing and high-rate mice don't reprogram a timer for every input report.
static void arm(struct Idle* idle, uint64_t elapsed) {
    if (!idle->timer)
        return;
    uint64_t delay = idle->lock_ns;
    if (idle->blank_ns && !idle->blanked && (!delay || idle->blank_ns < delay))
        delay = idle->blank_ns;
    uint64_t ms = delay > elapsed ? (delay - elapsed - 1) / 1000000 + 1 : 1;
    if (!delay || idle->inhibited || idle->parked || idle->locking)
        ms = 0;
    wl_event_source_timer_update(idle->timer, ms > INT_MAX ? INT_MAX : (int)ms);
}

bool idle_activity(struct Desktop* desktop) {
    struct Idle* idle = &desktop->idle;
    if (idle->parked || idle->locking)
        return false;
    wlr_idle_notifier_v1_notify_activity(idle->notifier, desktop->input.seat);
    if (idle->timer)
        idle->activity = probe_clock();
    if (idle->blanked) {
        blank(desktop, false);
        arm(idle, 0);
    }
    return true;
}

int idle_power(struct Desktop* desktop, const char* mode) {
    if (!strcmp(mode, "on")) {
        idle_activity(desktop);
        return 0;
    }
    if (strcmp(mode, "off"))
        return EINVAL;
    blank(desktop, true);
    arm(&desktop->idle, 0);
    return 0;
}

struct Inhibitor {
    struct wl_listener destroy, unmap;
    struct Desktop* desktop;
};

static void inhibitor_gone(struct wl_listener* listener, void* data) {
    (void)data;
    struct Inhibitor* watch = wl_container_of(listener, watch, destroy);
    wl_list_remove(&watch->destroy.link);
    wl_list_remove(&watch->unmap.link);
    refresh_idle(watch->desktop);
    free(watch);
}

static void inhibitor_unmap(struct wl_listener* listener, void* data) {
    (void)data;
    struct Inhibitor* watch = wl_container_of(listener, watch, unmap);
    refresh_idle(watch->desktop);
}

static void track_inhibitor(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, idle.inhibitor);
    struct wlr_idle_inhibitor_v1* inhibitor = data;
    struct Inhibitor* watch = calloc(1, sizeof(*watch));
    if (!watch) {
        wl_resource_post_no_memory(inhibitor->resource);
        return;
    }
    watch->desktop = desktop;
    subscribe(&inhibitor->events.destroy, &watch->destroy, inhibitor_gone);
    subscribe(&inhibitor->surface->events.unmap, &watch->unmap, inhibitor_unmap);
    refresh_idle(desktop);
}

// A surface can retain wl_output membership while it is unmapped or
// suspended on another workspace. Only a mapped, enabled scene branch may
// inhibit the seat. Never depend on the client destroying its inhibitor.
static bool inhibitor_visible(struct wlr_surface* surface) {
    if (!surface->mapped || wl_list_empty(&surface->current_outputs))
        return false;
    struct View* view = view_for_surface(surface);
    if (view) {
        struct wlr_scene_node* node = &view->tree->node;
        for (;;) {
            if (!node->enabled)
                return false;
            if (!node->parent)
                break;
            node = &node->parent->node;
        }
    }
    return true;
}

void refresh_idle(struct Desktop* desktop) {
    struct Idle* idle = &desktop->idle;
    if (!idle->inhibit || !desktop->running)
        return;
    bool visible = false;
    struct wlr_idle_inhibitor_v1* inhibitor;
    wl_list_for_each(inhibitor, &idle->inhibit->inhibitors, link) {
        // Destruction is signalled before wlroots unlinks the inhibitor.
        if (wl_signal_get(&inhibitor->events.destroy, inhibitor_gone) &&
            inhibitor_visible(inhibitor->surface)) {
            visible = true;
            break;
        }
    }
    if (visible != idle->inhibited) {
        idle->inhibited = visible;
        wlr_idle_notifier_v1_set_inhibited(idle->notifier, visible);
        idle->activity = probe_clock();
        arm(idle, 0);
    }
}

int set_lock_style(struct Desktop* desktop, const char* style) {
    if (!strcmp(style, "console"))
        desktop->idle.lock_layout = TU_LOCK_CONSOLE;
    else if (!strcmp(style, "night"))
        desktop->idle.lock_layout = TU_LOCK_NIGHT;
    else if (!strcmp(style, "light"))
        desktop->idle.lock_layout = TU_LOCK_LIGHT;
    else
        return EINVAL;
    return 0;
}

int protect_login(struct Desktop* desktop) {
    struct Idle* idle = &desktop->idle;
    if (idle->locking || idle->parked)
        return EBUSY;
    if (!desktop->native)
        return ENOTSUP;
    const struct tunix_lock_request style = {'L', idle->lock_layout, desktop->appearance.accent};
    if (!native_lock(desktop->native, &style))
        return EAGAIN;
    idle->locking = true;
    edit_layout(desktop, "");
    end_interactions(desktop);
    blank(desktop, true);
    arm(idle, 0);
    return 0;
}

static int idle_timeout(void* opaque) {
    struct Desktop* desktop = opaque;
    struct Idle* idle = &desktop->idle;
    refresh_idle(desktop);
    if (idle->inhibited || idle->parked || idle->locking)
        return 0;
    const uint64_t now = probe_clock();
    uint64_t elapsed = now >= idle->activity ? now - idle->activity : 0;
    if (idle->lock_ns && elapsed >= idle->lock_ns) {
        if (!protect_login(desktop))
            return 0;
        // Avoid a busy loop if the initial seat handoff is still pending.
        idle->activity = now;
        elapsed = 0;
    }
    if (idle->blank_ns && elapsed >= idle->blank_ns)
        blank(desktop, true);
    arm(idle, elapsed);
    return 0;
}

static void transition(void* opaque, unsigned operation) {
    struct Desktop* desktop = opaque;
    struct Idle* idle = &desktop->idle;
    switch (operation) {
    case TU_SEAT_SUSPEND_OUTPUT:
        idle->parked = true;
        monitors_power(desktop, false);
        end_interactions(desktop);
        arm(idle, 0);
        break;
    case TU_SEAT_LOCKED:
        idle->confirmed = true;
        if (idle->client)
            wlr_session_lock_v1_send_locked(idle->client);
        break;
    case TU_SEAT_RESUME_OUTPUT:
        idle->parked = idle->locking = idle->confirmed = false;
        if (idle->client)
            wlr_session_lock_v1_destroy(idle->client);
        idle_activity(desktop);
        arm(idle, 0);
        keyboard_focus(desktop, desktop->input.layer_focus);
        break;
    }
}

bool private_lock(const struct Desktop* desktop, const struct wl_global* global) {
    return desktop->idle.locks && desktop->idle.locks->global == global;
}

static void lock_surface(struct wl_listener* listener, void* data) {
    (void)listener;
    struct wlr_session_lock_surface_v1* surface = data;
    int width, height;
    wlr_output_effective_resolution(surface->output, &width, &height);
    // The native credential surface takes precedence. Do not forward keys
    // or display arbitrary client content over a trusted password prompt.
    wlr_session_lock_surface_v1_configure(surface, width, height);
}

static void lock_gone(struct wl_listener* listener, void* data) {
    (void)data;
    struct Idle* idle = wl_container_of(listener, idle, destroy);
    wl_list_remove(&idle->destroy.link);
    wl_list_remove(&idle->surface.link);
    idle->client = NULL;
}

static void request_lock(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, idle.request);
    struct Idle* idle = &desktop->idle;
    struct wlr_session_lock_v1* lock = data;
    if (idle->client || protect_login(desktop)) {
        wlr_session_lock_v1_destroy(lock);
        return;
    }
    idle->client = lock;
    subscribe(&lock->events.new_surface, &idle->surface, lock_surface);
    subscribe(&lock->events.destroy, &idle->destroy, lock_gone);
}

static uint64_t duration(const char* name) {
    const char* value = getenv(name);
    char* end;
    if (!value || *value < '0' || *value > '9')
        return 0;
    uint64_t seconds = strtoull(value, &end, 10);
    return *end || seconds > UINT64_MAX / 1000000000 ? 0 : seconds * 1000000000;
}

// Only the three ASCII layout IDs are meaningful here. In particular an
// account preference cannot supply a greeter executable or an unlock action.
static void read_greeter(void* data, const char* key, const char* value) {
    if (!strcmp(key, "greeter"))
        set_lock_style(data, value);
}

void reload_lock_style(struct Desktop* desktop) {
    desktop->idle.lock_layout = TU_LOCK_NIGHT;
    const char* style = getenv("TVVT_LOCK_STYLE");
    if (style && !set_lock_style(desktop, style))
        return;
    // Use the existing Qt settings file even on desktops without a panel.
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    char path[PATH_MAX];
    int n = config && *config == '/'
                ? snprintf(path, sizeof(path), "%s/tvvt-shell/settings.ini", config)
            : home && *home == '/'
                ? snprintf(path, sizeof(path), "%s/.config/tvvt-shell/settings.ini", home)
                : -1;
    if (n > 0 && (size_t)n < sizeof(path))
        appearance_read(path, "", read_greeter, desktop);
}

bool start_idle(struct Desktop* desktop) {
    struct Idle* idle = &desktop->idle;
    reload_lock_style(desktop);
    idle->notifier = wlr_idle_notifier_v1_create(desktop->display);
    idle->inhibit = wlr_idle_inhibit_v1_create(desktop->display);
    if (!idle->notifier || !idle->inhibit)
        return false;
    subscribe(&idle->inhibit->events.new_inhibitor, &idle->inhibitor, track_inhibitor);
    if (desktop->native) {
        idle->locks = wlr_session_lock_manager_v1_create(desktop->display);
        if (!idle->locks)
            return false;
        subscribe(&idle->locks->events.new_lock, &idle->request, request_lock);
        native_watch(desktop->native, transition, desktop);
        idle->lock_ns = duration("TVVT_LOCK_SECONDS");
    }
    idle->blank_ns = duration("TVVT_BLANK_SECONDS");
    if (idle->blank_ns || idle->lock_ns) {
        idle->activity = probe_clock();
        idle->timer = wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display),
                                              idle_timeout, desktop);
        if (!idle->timer)
            return false;
        arm(idle, 0);
    }
    return true;
}

void stop_idle(struct Desktop* desktop) {
    if (desktop->idle.timer)
        wl_event_source_remove(desktop->idle.timer);
    if (desktop->idle.inhibitor.notify)
        wl_list_remove(&desktop->idle.inhibitor.link);
    if (desktop->idle.locks)
        wl_list_remove(&desktop->idle.request.link);
}
