// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "tvvt-shell-v1-server.h"

struct AppearanceBinding {
    struct Desktop* desktop;
    struct wl_resource* resource;
    struct wl_list link;
};

static void send_panel_theme(struct Desktop* desktop, struct wl_resource* resource) {
    const enum appearance_theme theme = desktop->appearance.panel;
    char path[PATH_MAX] = "";
    if (theme != APPEARANCE_DEFAULT) {
        snprintf(path, sizeof(path), "/usr/share/tunix-appearance/waybar-%s.css",
                 appearance_theme_id(theme));
        if (access(path, R_OK))
            path[0] = 0;
    }
    tunix_appearance_v1_send_panel_theme(resource, path);
}

static void send_desktop_style(struct Desktop* desktop, struct wl_resource* resource) {
    if (wl_resource_get_version(resource) >= TUNIX_APPEARANCE_V1_DESKTOP_STYLE_SINCE_VERSION)
        tunix_appearance_v1_send_desktop_style(resource, desktop->appearance.style,
                                               desktop->appearance.accent);
}

static void reload_appearance(void* data) {
    struct Desktop* desktop = data;
    desktop->appearance_reload = NULL;
    const struct appearance_themes previous = desktop->appearance;
    desktop->appearance = appearance_get_themes();
    reload_lock_style(desktop);
    load_shortcuts(desktop);
    if (strcmp(previous.cursor_theme, desktop->appearance.cursor_theme) &&
        !refresh_cursor_theme(desktop))
        strcpy(desktop->appearance.cursor_theme, previous.cursor_theme);
    if (previous.big_terminal != desktop->appearance.big_terminal) {
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) refresh_terminal(output);
    }
    if (previous.reduced_motion != desktop->appearance.reduced_motion) {
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) stop_transition(output);
    }
    refresh_overview(desktop);
    const bool style_changed = previous.style != desktop->appearance.style ||
                               previous.accent != desktop->appearance.accent;
    if (style_changed || desktop->appearance.frame != previous.frame ||
        desktop->appearance.shadows != previous.shadows) {
        const int old_border = desktop->decor_theme.border;
        const int old_title = desktop->decor_theme.title_height;
        load_decoration_theme(desktop);
        const bool metrics_changed = old_border != desktop->decor_theme.border ||
                                     old_title != desktop->decor_theme.title_height;
        if (metrics_changed)
            end_grab(desktop);
        struct View* view;
        wl_list_for_each(view, &desktop->views, link) {
            if (view->background || !view->toplevel->base->initialized)
                continue;
            view->title_width = 0;
            layout_view(view, metrics_changed);
        }
        if (metrics_changed) {
            struct Output* output;
            wl_list_for_each(output, &desktop->outputs, link) reflow(output->active);
        }
    }
    struct AppearanceBinding* binding;
    wl_list_for_each(binding, &desktop->appearance_bindings, link) {
        struct wl_resource* resource = binding->resource;
        struct wl_client* client = wl_resource_get_client(resource);
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            if (client == output->terminal_child.connection)
                tunix_appearance_v1_send_reload_terminal(resource);
        }
        if (client == desktop->panel_child.connection &&
            desktop->appearance.panel != previous.panel)
            send_panel_theme(desktop, resource);
        // Panel layout and greeter preferences can change without an accent change.
        send_desktop_style(desktop, resource);
    }
}

static void request_appearance_reload(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    const struct AppearanceBinding* binding = wl_resource_get_user_data(resource);
    struct Desktop* desktop = binding->desktop;
    if (!desktop->appearance_reload)
        desktop->appearance_reload = wl_event_loop_add_idle(
            wl_display_get_event_loop(desktop->display), reload_appearance, desktop);
}

static void review_sharing(struct wl_client* client, struct wl_resource* resource) {
    struct Desktop* desktop = wl_resource_get_user_data(resource);
    struct wlr_seat_client* focused = desktop->input.seat->keyboard_state.focused_client;
    if (focused && focused->client == client)
        share_settings(desktop);
}

static void destroy_appearance(struct wl_client* client, struct wl_resource* resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void release_appearance(struct wl_resource* resource) {
    struct AppearanceBinding* binding = wl_resource_get_user_data(resource);
    wl_list_remove(&binding->link);
    free(binding);
}

void bind_appearance(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct tunix_appearance_v1_interface interface = {
        .destroy = destroy_appearance,
        .reload = request_appearance_reload,
    };
    struct Desktop* desktop = data;
    struct AppearanceBinding* binding = calloc(1, sizeof(*binding));
    if (!binding) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource* resource =
        wl_resource_create(client, &tunix_appearance_v1_interface, version, id);
    if (!resource) {
        free(binding);
        wl_client_post_no_memory(client);
        return;
    }
    binding->desktop = desktop;
    binding->resource = resource;
    wl_list_insert(&desktop->appearance_bindings, &binding->link);
    wl_resource_set_implementation(resource, &interface, binding, release_appearance);
    if (client == desktop->panel_child.connection)
        send_panel_theme(desktop, resource);
    send_desktop_style(desktop, resource);
}

static void bind_settings(struct wl_client* client, void* data, uint32_t version, uint32_t id) {
    static const struct tvvt_settings_v1_interface impl = {
        .destroy = destroy_appearance,
        .review_sharing = review_sharing,
    };
    struct wl_resource* resource =
        wl_resource_create(client, &tvvt_settings_v1_interface, version, id);
    if (resource)
        wl_resource_set_implementation(resource, &impl, data, NULL);
    else
        wl_client_post_no_memory(client);
}

bool register_settings(struct Desktop* desktop) {
    return wl_global_create(desktop->display, &tvvt_settings_v1_interface, 1, desktop,
                            bind_settings);
}
