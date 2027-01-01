// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "tvvt-shell-v1-server.h"

// A shell may manage the desktop, including its nested test outputs. This is
// a connection capability. A PID, app_id or arbitrary same-user client cannot
// substitute for the socketpair created by launch().
struct Shell {
    struct Desktop* desktop;
    struct wl_resource* resource;
    struct wl_list link;
    bool dirty;
    unsigned layout_detail;
};

bool edit_layout(struct Desktop* desktop, const char* output) {
    struct Shell* shell;
    bool sent = false;
    wl_list_for_each(shell, &desktop->shells, link) {
        if (wl_resource_get_version(shell->resource) >= TVVT_SHELL_V1_EDIT_LAYOUT_SINCE_VERSION) {
            tvvt_shell_v1_send_edit_layout(shell->resource, output);
            sent = true;
        }
    }
    return sent;
}

static bool overlaps(const struct Output* output, const struct wlr_box* rect) {
    struct View* view;
    // The active workspace tracks mapped application windows only. Other
    // outputs, parked workspaces and the Big Terminal cannot obscure a bar.
    wl_list_for_each(view, &output->active->recent, recent) {
        struct wlr_box intersection;
        if (!view->minimized && (!output->active->full || output->active->full == view) &&
            wlr_box_intersection(&intersection, &view->box, rect))
            return true;
    }
    return false;
}

// Observe only the subscribing shell's own surfaces. Coalescing on the event
// loop avoids intermediate tiling positions and never retains a View or Panel.
static void layout_report(void* data) {
    struct Desktop* desktop = data;
    desktop->layout_idle = NULL;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->wlr || !output->active)
            continue;
        struct Panel* panel;
        wl_list_for_each(panel, &output->panels, link) {
            if (!panel->mapped)
                continue;
            struct wlr_scene_node* node = &panel->scene->tree->node;
            struct wlr_box box = {node->x, node->y, panel->width, panel->height};
            bool covered = desktop->overlap_observers && overlaps(output, &box);
            if (panel->covered == covered && wlr_box_equal(&box, &panel->observed))
                continue;
            panel->covered = covered;
            panel->observed = box;
            struct Shell* shell;
            wl_list_for_each(shell, &desktop->shells, link) {
                if (shell->layout_detail)
                    tvvt_shell_v1_send_layer_placement(
                        shell->resource, output->wlr->name, panel->surface->namespace, box.x, box.y,
                        box.width, box.height, shell->layout_detail == 2 && covered);
            }
        }
    }
}

void queue_layout_report(struct Desktop* desktop) {
    if (!desktop->layout_idle)
        desktop->layout_idle = wl_event_loop_add_idle(wl_display_get_event_loop(desktop->display),
                                                      layout_report, desktop);
}

static void observe_layout(struct wl_client* client, struct wl_resource* resource,
                           uint32_t detail) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    struct Desktop* desktop = shell->desktop;
    if (shell->layout_detail)
        --desktop->layout_observers;
    if (shell->layout_detail == 2)
        --desktop->overlap_observers;
    shell->layout_detail = detail <= 2 ? detail : 0;
    if (shell->layout_detail) {
        ++desktop->layout_observers;
        if (detail == 2)
            ++desktop->overlap_observers;
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            struct Panel* panel;
            wl_list_for_each(panel, &output->panels, link) panel->observed.width = 0;
        }
        queue_layout_report(desktop);
    } else if (!desktop->layout_observers && desktop->layout_idle) {
        wl_event_source_remove(desktop->layout_idle);
        desktop->layout_idle = NULL;
    }
}

void announce_outputs(struct Desktop* desktop) {
    struct Shell* shell;
    wl_list_for_each(shell, &desktop->shells, link) {
        if (!shell->dirty) {
            tvvt_shell_v1_send_changed(shell->resource);
            shell->dirty = true;
        }
    }
}

static void enumerate(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    struct Output* output;
    wl_list_for_each(output, &shell->desktop->outputs, link) {
        if (output->retired)
            continue;
        char slot[32];
        snprintf(slot, sizeof(slot), "%llu", (unsigned long long)output->id);
        tvvt_shell_v1_send_monitor(
            resource, slot, output->wlr ? output->wlr->name : "", output->root->node.x,
            output->root->node.y, output->bounds.width, output->bounds.height,
            output->cadence                           ? output->cadence
            : output->wlr && output->wlr->refresh > 0 ? (uint32_t)output->wlr->refresh
                                                      : 0,
            output->terminal != NULL);
    }
    tvvt_shell_v1_send_done(resource);
    shell->dirty = false;
}

static struct Output* find_slot(struct Desktop* desktop, const char* id) {
    if (!*id || strspn(id, "0123456789") != strlen(id))
        return NULL;
    errno = 0;
    uint64_t number = strtoull(id, NULL, 10);
    if (errno)
        return NULL;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs,
                     link) if (output->id == number && !output->retired) return output;
    return NULL;
}

static void attach(struct wl_client* client, struct wl_resource* resource, const char* slot,
                   int32_t width, int32_t height, uint32_t millihertz) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    struct Output* reuse = find_slot(shell->desktop, slot);
    int error =
        *slot && !reuse ? ENOENT : attach_virtual(shell->desktop, reuse, width, height, millihertz);
    tvvt_shell_v1_send_result(resource, error);
}

static void detach(struct wl_client* client, struct wl_resource* resource,
                   struct wl_resource* object) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    struct wlr_output* output = wlr_output_from_resource(object);
    int error = !output ? ESTALE : shell->desktop->native ? EACCES : 0;
    if (!error)
        wlr_output_destroy(output);
    tvvt_shell_v1_send_result(resource, error);
}

static void retire(struct wl_client* client, struct wl_resource* resource, const char* slot) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    struct Output* output = find_slot(shell->desktop, slot);
    int error = !output ? ENOENT : output->wlr ? EBUSY : 0;
    if (!error) {
        // Closing the private connection hangs up this PTY. Let SIGCHLD
        // collect the output only after the child really has exited.
        if (output->terminal_child.connection)
            wl_client_destroy(output->terminal_child.connection);
        output->retired = !output->active;
        collect_output(output);
        announce_outputs(shell->desktop);
    }
    tvvt_shell_v1_send_result(resource, error);
}

int desktop_action(struct Desktop* desktop, const char* name, const char* argument) {
    if (desktop->idle.parked || desktop->idle.locking)
        return EBUSY;
    if (!strcmp(name, "lock-style"))
        return set_lock_style(desktop, argument);
    if (!strcmp(name, "lock") && !*argument)
        return protect_login(desktop);
    if (!strcmp(name, "overview") && !*argument)
        return toggle_overview(desktop);
    if (!strcmp(name, "power"))
        return idle_power(desktop, argument);
    if (!strcmp(name, "scale") || !strcmp(name, "rotate") || !strcmp(name, "monitor-layout"))
        return output_action(desktop, name, argument);
    if (!strcmp(name, "layout") || !strcmp(name, "floating") || !strcmp(name, "ratio") ||
        !strcmp(name, "split") || !strcmp(name, "swap"))
        return tiling_action(desktop, name, argument);
    if (!strcmp(name, "snap"))
        return snap(desktop->input.focus, argument);
    if (!strcmp(name, "edit-panels") && !*argument) {
        struct Output* output = desktop->current;
        return output && output->wlr && edit_layout(desktop, output->wlr->name) ? 0 : ENODEV;
    }
    if (!strcmp(name, "launcher"))
        return open_launcher(desktop, argument) ? 0 : EBUSY;
    if (*argument)
        return workspace_action(desktop, name, argument);
    if (!strcmp(name, "screenshot") || !strcmp(name, "region"))
        return screenshot(desktop, !strcmp(name, "region"));
    if (!strcmp(name, "sharing"))
        return share_settings(desktop);
    if (!strcmp(name, "terminal"))
        return spawn_application(desktop, "/usr/bin/tvvtt", "--window") ? 0 : errno;
    if (!strcmp(name, "files")) {
        // Respect the user's directory handler and the public Wayland socket.
        const char* home = getenv("HOME");
        if (!home || *home != '/')
            return ENOENT;
        return spawn_application(desktop, "/usr/bin/xdg-open", home) ? 0 : errno;
    }
    if (!strcmp(name, "reload"))
        return load_shortcuts(desktop) ? 0 : EINVAL;
    if (!strcmp(name, "revoke-actions")) {
        revoke_actions(desktop);
        return 0;
    }
    struct View* view = desktop->input.focus;
    if (view && !view->background) {
        if (!strcmp(name, "close")) {
            close_view(view);
            return 0;
        }
        if (!strcmp(name, "maximize")) {
            set_maximized(view, !view->maximized);
            return 0;
        }
        if (!strcmp(name, "fullscreen")) {
            set_fullscreen(view, !is_fullscreen(view));
            return 0;
        }
        if (!strcmp(name, "minimize")) {
            set_minimized(view, true);
            return 0;
        }
    }
    if (!strcmp(name, "toggle-terminal"))
        toggle_terminal(desktop);
    else if (!strcmp(name, "logout"))
        wl_display_terminate(desktop->display);
    else
        return workspace_action(desktop, name, argument);
    return 0;
}

static void action(struct wl_client* client, struct wl_resource* resource, const char* name,
                   const char* argument) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    tvvt_shell_v1_send_result(resource, desktop_action(shell->desktop, name, argument));
}

static void destroy(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void media(struct wl_client* client, struct wl_resource* resource, uint32_t cookie,
                  const char* id, const char* operation, const char* attachment) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    request_media(shell->desktop, resource, cookie, id, operation, attachment);
}

static void cancel(struct wl_client* client, struct wl_resource* resource, uint32_t cookie) {
    (void)client;
    struct Shell* shell = wl_resource_get_user_data(resource);
    if (cookie)
        cancel_media(shell->desktop, resource, cookie);
}

struct Desktop* shell_desktop(struct wl_resource* resource) {
    struct Shell* shell = wl_resource_get_user_data(resource);
    return shell->desktop;
}

static void release_shell(struct wl_resource* resource) {
    struct Shell* shell = wl_resource_get_user_data(resource);
    if (shell->desktop->launcher_owner == resource) {
        shell->desktop->launcher_owner = NULL;
        close_launcher(shell->desktop);
    }
    observe_layout(NULL, resource, 0);
    cancel_media(shell->desktop, resource, 0);
    wl_list_remove(&shell->link);
    free(shell);
}

void bind_shell(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct tvvt_shell_v1_interface methods = {
        .destroy = destroy,
        .enumerate = enumerate,
        .attach = attach,
        .detach = detach,
        .retire = retire,
        .action = action,
        .media = media,
        .cancel_media = cancel,
        .subscribe_launcher = subscribe_launcher,
        .finish_launcher = finish_launcher,
        .resume_launcher = resume_launcher,
        .observe_layout = observe_layout,
    };
    struct Desktop* desktop = data;
    if (desktop->panel_child.connection != client) {
        wl_client_post_implementation_error(client, "shell connection required");
        return;
    }
    struct Shell* shell = calloc(1, sizeof(*shell));
    if (!shell ||
        !(shell->resource = wl_resource_create(client, &tvvt_shell_v1_interface, version, id))) {
        free(shell);
        wl_client_post_no_memory(client);
        return;
    }
    shell->desktop = desktop;
    wl_list_insert(&desktop->shells, &shell->link);
    wl_resource_set_implementation(shell->resource, &methods, shell, release_shell);
}
