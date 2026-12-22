// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// The panel's private Wayland connection is the sole binding allowed by the
// compositor's global filter. Task handles belong to one mapped incarnation.
void publish_task(struct View* view) {
    if (!view->task)
        return;
    wlr_foreign_toplevel_handle_v1_set_activated(view->task, view->desktop->input.focus == view);
    wlr_foreign_toplevel_handle_v1_set_fullscreen(view->task, is_fullscreen(view));
    wlr_foreign_toplevel_handle_v1_set_maximized(view->task, view->maximized);
    wlr_foreign_toplevel_handle_v1_set_minimized(view->task, view->minimized);
}

void title_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, title);
    if (view->task)
        wlr_foreign_toplevel_handle_v1_set_title(
            view->task, view->toplevel->title ? view->toplevel->title : "");
    view->title_width = 0;
    paint_frame(view);
}

void app_id_changed(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, app_id);
    if (view->task)
        wlr_foreign_toplevel_handle_v1_set_app_id(
            view->task, view->toplevel->app_id ? view->toplevel->app_id : "");
}

static void task_activate(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, task_activate);
    struct wlr_foreign_toplevel_handle_v1_activated_event* event = data;
    if (event->seat != view->desktop->input.seat)
        return;
    if (view->space->full && view->space->full != view)
        set_fullscreen(view->space->full, false);
    set_minimized(view, false);
    focus_view(view->desktop, view);
}

static void task_maximize(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, task_maximize);
    struct wlr_foreign_toplevel_handle_v1_maximized_event* event = data;
    set_maximized(view, event->maximized);
}

static void task_minimize(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, task_minimize);
    struct wlr_foreign_toplevel_handle_v1_minimized_event* event = data;
    wlr_log(WLR_DEBUG, "Taskbar %s", event->minimized ? "minimize" : "restore");
    set_minimized(view, event->minimized);
    if (!event->minimized) {
        if (view->space->full && view->space->full != view)
            set_fullscreen(view->space->full, false);
        focus_view(view->desktop, view);
    }
}

static void task_close(struct wl_listener* listener, void* data) {
    (void)data;
    struct View* view = wl_container_of(listener, view, task_close);
    wlr_xdg_toplevel_send_close(view->toplevel);
}

static void task_fullscreen(struct wl_listener* listener, void* data) {
    struct View* view = wl_container_of(listener, view, task_fullscreen);
    struct wlr_foreign_toplevel_handle_v1_fullscreen_event* event = data;
    if (event->output && event->output != view_output(view)->wlr)
        return;
    if (event->fullscreen) {
        set_minimized(view, false);
        focus_view(view->desktop, view);
    }
    set_fullscreen(view, event->fullscreen);
}

void add_task(struct View* view) {
    struct wlr_foreign_toplevel_handle_v1* handle =
        wlr_foreign_toplevel_handle_v1_create(view->desktop->tasks);
    if (!handle)
        return;
    view->task = handle;
    title_changed(&view->title, NULL);
    app_id_changed(&view->app_id, NULL);
    subscribe(&handle->events.request_activate, &view->task_activate, task_activate);
    subscribe(&handle->events.request_maximize, &view->task_maximize, task_maximize);
    subscribe(&handle->events.request_minimize, &view->task_minimize, task_minimize);
    subscribe(&handle->events.request_close, &view->task_close, task_close);
    subscribe(&handle->events.request_fullscreen, &view->task_fullscreen, task_fullscreen);
    if (view_output(view)->wlr)
        wlr_foreign_toplevel_handle_v1_output_enter(handle, view_output(view)->wlr);
    publish_task(view);
}

void remove_task(struct View* view) {
    if (!view->task)
        return;
    wl_list_remove(&view->task_activate.link);
    wl_list_remove(&view->task_maximize.link);
    wl_list_remove(&view->task_minimize.link);
    wl_list_remove(&view->task_close.link);
    wl_list_remove(&view->task_fullscreen.link);
    wlr_foreign_toplevel_handle_v1_destroy(view->task);
    view->task = NULL;
}
