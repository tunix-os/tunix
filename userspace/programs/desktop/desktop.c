// Nested desktop built on wlroots. Physical seat and scanout admission belong
// to a backend, independently of the terminal, panel and window roles here.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <wchar.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client-core.h>
#include <wlr/backend/wayland.h>
#include <wlr/render/allocator.h>
#include <wlr/render/pixman.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/xcursor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/util/log.h>
#include <drm_fourcc.h>
#include <xkbcommon/xkbcommon.h>
#include "native.h"
#include "appearance_config.h"
#include "tunix-appearance-v1-server.h"

struct Desktop;

struct Child {
    pid_t pid;
    struct wl_client *connection;
    struct wl_listener destroy;
};

enum Button { MINIMIZE, MAXIMIZE, CLOSE, BUTTON_COUNT };

struct DecorationTheme {
    int border, title_height;
    float active[4], inactive[4], accent[4], muted_accent[4];
    enum appearance_frame_style style;
    uint32_t ink;
    enum Button buttons[BUTTON_COUNT];
    char font[PATH_MAX];
};

struct View {
    struct Desktop *desktop;
    struct wlr_xdg_toplevel *toplevel;
    struct wlr_scene_tree *tree, *content, *chrome;
    struct wlr_scene_rect *back, *title_fill;
    struct wlr_scene_buffer *title_image;
    struct wlr_box floating, box;
    int title_width, title_start, title_span;
    bool background, maximized, minimized;
    struct wlr_xdg_toplevel_decoration_v1 *decoration;
    struct wlr_foreign_toplevel_handle_v1 *task;
    struct wl_listener commit, trace_commit, map, unmap, destroy, fullscreen, maximize, minimize, move, resize;
    struct wl_listener decoration_mode, decoration_destroy, title, app_id;
    struct wl_listener task_activate, task_maximize, task_minimize, task_close, task_fullscreen;
    unsigned trace_sequence;
};

struct Panel {
    struct wlr_layer_surface_v1 *surface;
    struct wlr_scene_layer_surface_v1 *scene;
    struct wl_listener commit, map, unmap, destroy;
};

struct PendingPopup {
    struct Desktop *desktop;
    struct wlr_xdg_popup *popup;
    struct wl_listener commit, destroy;
};

struct InputFrame {
    char client[48];
    unsigned sequence, input_ms;
    uint64_t dispatch, commit, uploaded;
    struct NativeFrameTiming output;
};

struct FrameProbe {
    struct InputFrame *rows;
    struct InputFrame pending, submitted;
    struct View *target;
    size_t count, capacity;
    bool awaiting;
};

struct KeyForward {
    uint64_t ns, received, flushing, frame_start, frame_end, frame_cpu;
    struct NativeFrameTiming timing;
    uint32_t code;
};

struct Desktop {
    struct NativeDesktop *native;
    struct wl_display *display;
    struct wlr_scene *scene;
    struct wlr_scene_tree *background, *windows, *panels, *fullscreen;
    struct wlr_scene_rect *blank;
    struct wlr_output *output;
    struct wlr_scene_output *scene_output;
    struct wlr_seat *seat;
    struct wlr_cursor *cursor;
    struct wlr_xcursor_manager *theme;
    struct wlr_layer_shell_v1 *layer_shell;
    struct wlr_xdg_decoration_manager_v1 *decorations;
    struct wlr_foreign_toplevel_manager_v1 *tasks;
    struct DecorationTheme decor_theme;
    struct appearance_themes appearance;
    struct wl_event_source *appearance_reload;
    struct wl_list appearance_bindings;
    FT_Library fonts;
    FT_Face title_font;
    struct View *grab;
    struct wlr_box grab_box;
    double grab_x, grab_y;
    double pointer_x, pointer_y;
    uint32_t grab_edges, grab_button;
    struct wl_listener new_decoration, selection;
    struct View *terminal, *focus, *full;
    struct Panel panel;
    struct Child terminal_child, panel_child;
    const char *panel_path;
    struct wl_event_source *panel_retry;
    sigset_t child_mask;
    bool terminal_above, terminal_shortcut;
    struct wlr_box usable;
    struct FrameProbe probe;
    struct KeyForward *key_forwards;
    size_t key_count, key_capacity, key_batch_start;
    uint64_t last_frame_start, last_frame_end, last_frame_cpu;
    struct NativeFrameTiming last_frame_timing;
    struct wl_client *key_flush_client;
    bool key_flush, game_frame_delay;
    struct wl_listener frame, mode, committed, output_destroy, toplevel, popup, layer, input;
    struct wl_listener motion, absolute, button, axis, pointer_frame, set_cursor, set_shape;
    int status;
};

static uint64_t clock_sample(clockid_t clock) {
    struct timespec now;
    if (clock_gettime(clock, &now))
        return 0;
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static uint64_t probe_clock(void) {
    return clock_sample(CLOCK_MONOTONIC);
}

static void flush_key_batch(void *opaque) {
    struct Desktop *desktop = opaque;
    if (desktop->key_flush_client) {
        const uint64_t flushing = probe_clock();
        wl_client_flush(desktop->key_flush_client);
        for (size_t i = desktop->key_batch_start; i < desktop->key_count; ++i)
            desktop->key_forwards[i].flushing = flushing;
        desktop->key_flush_client = NULL;
    }
    desktop->key_batch_start = desktop->key_count;
}

static void probe_key(struct Desktop *desktop, uint32_t time) {
    struct FrameProbe *probe = &desktop->probe;
    struct View *view = desktop->focus;
    const char *id = view ? view->toplevel->app_id : NULL;
    const char prefix[] = "org.tunix.W9.gui-";
    if (!id || strncmp(id, prefix, sizeof(prefix) - 1) || strlen(id) >= sizeof(probe->pending.client))
        return;
    probe->pending = (struct InputFrame){
        .sequence = ++view->trace_sequence, .input_ms = time, .dispatch = probe_clock(),
    };
    strcpy(probe->pending.client, id);
    probe->target = view;
}

static void probe_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, trace_commit);
    struct FrameProbe *probe = &view->desktop->probe;
    if (probe->target == view && !probe->pending.commit)
        probe->pending.commit = probe_clock();
}

static bool init_probe(struct FrameProbe *probe, const char *count) {
    if (!count)
        return true;
    char *end;
    unsigned long capacity = strtoul(count, &end, 10);
    if (!capacity || *end || capacity > SIZE_MAX / sizeof(*probe->rows))
        return false;
    probe->capacity = capacity;
    probe->rows = calloc(capacity, sizeof(*probe->rows));
    return probe->rows != NULL;
}

static void finish_probe(struct FrameProbe *probe) {
    for (size_t i = 0; i < probe->count; ++i) {
        const struct InputFrame *r = &probe->rows[i];
        fprintf(stdout, "W9FRAME %s %u %u %llu %llu %llu %llu %llu %llu %llu\n",
                r->client, r->sequence, r->input_ms, (unsigned long long)r->dispatch,
                (unsigned long long)r->commit, (unsigned long long)r->uploaded,
                (unsigned long long)r->output.paint, (unsigned long long)r->output.present,
                (unsigned long long)r->output.exported, (unsigned long long)r->output.retired);
    }
    free(probe->rows);
}

static void subscribe(struct wl_signal *signal, struct wl_listener *listener,
                   wl_notify_func_t notify) {
    listener->notify = notify;
    wl_signal_add(signal, listener);
}

static void focus_view(struct Desktop *desktop, struct View *view);
static void focus_remaining(struct View *view);
static void set_fullscreen(struct View *view, bool active);
static void set_maximized(struct View *view, bool active);
static void set_minimized(struct View *view, bool active);
static void begin_grab(struct View *view, uint32_t edges);
static void end_grab(struct Desktop *desktop);
static void layout_view(struct View *view, bool configure);

#include "decorations.h"
#include "taskbar.h"

static void request_selection(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, selection);
    struct wlr_seat_request_set_selection_event *event = data;
    wlr_seat_set_selection(desktop->seat, event->source, event->serial);
}

static void focus_view(struct Desktop *desktop, struct View *view) {
    if (desktop->focus != view) {
        struct View *previous = desktop->focus;
        desktop->focus = view;
        if (previous) {
            wlr_xdg_toplevel_set_activated(previous->toplevel, false);
            paint_frame(previous);
            publish_task(previous);
        }
        if (view) {
            wlr_xdg_toplevel_set_activated(view->toplevel, true);
            paint_frame(view);
            publish_task(view);
        }
    }
    if (!view) {
        wlr_seat_keyboard_notify_clear_focus(desktop->seat);
        return;
    }
    if (!view->background && desktop->terminal_above) {
        desktop->terminal_above = false;
        wlr_scene_node_place_below(&desktop->background->node, &desktop->windows->node);
    }
    if (!view->background)
        wlr_scene_node_raise_to_top(&view->tree->node);
    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(desktop->seat);
    if (keyboard)
        wlr_seat_keyboard_notify_enter(desktop->seat, view->toplevel->base->surface,
            keyboard->keycodes, keyboard->num_keycodes, &keyboard->modifiers);
}

static void toggle_terminal(struct Desktop *desktop) {
    if (!desktop->terminal || !desktop->terminal->toplevel->base->surface->mapped)
        return;
    if (desktop->full)
        set_fullscreen(desktop->full, false);
    desktop->terminal_above = !desktop->terminal_above;
    if (desktop->terminal_above) {
        wlr_scene_node_place_above(&desktop->background->node, &desktop->windows->node);
        focus_view(desktop, desktop->terminal);
    } else {
        wlr_scene_node_place_below(&desktop->background->node, &desktop->windows->node);
        focus_remaining(desktop->terminal);
    }
}

static void layout_view(struct View *view, bool configure) {
    struct Desktop *desktop = view->desktop;
    view->box = view->floating;
    if (desktop->full == view) {
        view->box = (struct wlr_box){0};
        wlr_output_effective_resolution(desktop->output, &view->box.width, &view->box.height);
    } else if (view->maximized) {
        view->box = desktop->usable;
    }
    wlr_scene_node_set_position(&view->tree->node, view->box.x, view->box.y);
    const int border = framed(view) ? desktop->decor_theme.border : 0;
    const int title = framed(view) ? desktop->decor_theme.title_height : 0;
    wlr_scene_node_set_position(&view->content->node, border, border + title);
    if (configure) {
        // The size and decoration configure share a serial. Paint the new
        // extents only after the client commits the acknowledged mode.
        const bool frame = view->decoration && desktop->full != view &&
            view->decoration->scheduled_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
        const int inset = frame ? desktop->decor_theme.border : 0;
        const int width = view->box.width - 2 * inset;
        const int height = view->box.height - 2 * inset - (frame ? desktop->decor_theme.title_height : 0);
        if (width > 0 && height > 0)
            wlr_xdg_toplevel_set_size(view->toplevel, width, height);
    }
    paint_frame(view);
}

static void arrange(struct Desktop *desktop) {
    struct wlr_box bounds = {0};
    wlr_output_effective_resolution(desktop->output, &bounds.width, &bounds.height);
    struct wlr_box usable = bounds;
    struct Panel *panel = &desktop->panel;
    if (panel->surface && panel->surface->initialized) {
        // An unmapped panel may negotiate its initial size. Only visible
        // panels reserve any of the desktop's work area.
        struct wlr_box remaining = bounds;
        wlr_scene_layer_surface_v1_configure(panel->scene, &bounds, &remaining);
        if (panel->surface->surface->mapped && remaining.width > 0 && remaining.height > 0)
            usable = remaining;
    }
    desktop->usable = usable;
    if (desktop->terminal) {
        wlr_scene_node_set_position(&desktop->terminal->tree->node, usable.x, usable.y);
        if (desktop->terminal->toplevel->base->initialized)
            wlr_xdg_toplevel_set_size(desktop->terminal->toplevel, usable.width, usable.height);
    }
    wlr_scene_rect_set_size(desktop->blank, bounds.width, bounds.height);
    wlr_scene_node_set_enabled(&desktop->fullscreen->node, desktop->full != NULL);
    wlr_scene_node_set_enabled(&desktop->panels->node, desktop->full == NULL);
    if (desktop->full)
        layout_view(desktop->full, true);
    struct wlr_scene_node *node;
    wl_list_for_each(node, &desktop->windows->children, link) {
        struct View *view = node->data;
        if (view && view->toplevel->base->initialized)
            layout_view(view, view->maximized);
    }
}

static void place_window(struct View *view) {
    const struct wlr_box box = view->desktop->usable;
    view->floating = (struct wlr_box){box.x + box.width / 6, box.y + box.height / 6,
                                     box.width * 2 / 3, box.height * 2 / 3};
    layout_view(view, true);
}

static void set_fullscreen(struct View *view, bool active) {
    struct Desktop *desktop = view->desktop;
    if (view->background || (desktop->full == view) == active)
        return;
    if (active)
        set_minimized(view, false);
    if (desktop->grab == view)
        end_grab(desktop);
    if (active && desktop->full)
        set_fullscreen(desktop->full, false);
    desktop->full = active ? view : NULL;
    wlr_scene_node_reparent(&view->tree->node, active ? desktop->fullscreen : desktop->windows);
    wlr_xdg_toplevel_set_fullscreen(view->toplevel, active);
    layout_view(view, true);
    arrange(desktop);
    publish_task(view);
}

static void set_maximized(struct View *view, bool active) {
    if (view->background || view->maximized == active)
        return;
    if (view->desktop->grab == view)
        end_grab(view->desktop);
    view->maximized = active;
    wlr_xdg_toplevel_set_maximized(view->toplevel, active);
    layout_view(view, true);
    publish_task(view);
}

static void focus_remaining(struct View *view) {
    struct Desktop *desktop = view->desktop;
    if (desktop->focus != view)
        return;
    struct wlr_scene_node *node;
    wl_list_for_each_reverse(node, &desktop->windows->children, link) {
        struct View *other = node->data;
        if (other && other != view && !other->minimized && other->toplevel->base->surface->mapped) {
            focus_view(desktop, other);
            return;
        }
    }
    focus_view(desktop, !view->background && desktop->terminal &&
        desktop->terminal->toplevel->base->surface->mapped ? desktop->terminal : NULL);
}

static void set_minimized(struct View *view, bool active) {
    if (view->background || view->minimized == active)
        return;
    if (active && view->desktop->full == view)
        set_fullscreen(view, false);
    if (active && view->desktop->grab == view)
        end_grab(view->desktop);
    view->minimized = active;
    wlr_scene_node_set_enabled(&view->tree->node, !active);
    if (active)
        focus_remaining(view);
    publish_task(view);
}

static void view_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, commit);
    if (view->toplevel->base->initial_commit) {
        if (view->decoration)
            select_decoration(view);
        if (view->background) {
            arrange(view->desktop);
        } else {
            place_window(view);
            if (view->toplevel->requested.maximized)
                set_maximized(view, true);
            if (view->toplevel->requested.fullscreen)
                set_fullscreen(view, true);
        }
    } else if (!view->background && view->toplevel->base->surface->mapped) {
        // Size frames from acknowledged content, including fixed-size clients.
        layout_view(view, false);
    }
    struct FrameProbe *probe = &view->desktop->probe;
    if (probe->target == view && probe->pending.commit && !probe->pending.uploaded)
        probe->pending.uploaded = probe_clock();
}

static void view_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, map);
    if (!view->background)
        add_task(view);
    if (!view->minimized && (!view->desktop->full || view->desktop->full == view) &&
        (!view->background || !view->desktop->focus))
        focus_view(view->desktop, view);
}

static void view_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, unmap);
    struct Desktop *desktop = view->desktop;
    if (desktop->grab == view)
        desktop->grab = NULL;
    if (desktop->full == view) {
        desktop->full = NULL;
        wlr_scene_node_reparent(&view->tree->node, desktop->windows);
        arrange(desktop);
    }
    remove_task(view);
    focus_remaining(view);
    view->minimized = view->maximized = false;
    wlr_scene_node_set_enabled(&view->tree->node, true);
}

static void view_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, destroy);
    if (view->desktop->terminal == view)
        view->desktop->terminal = NULL;
    if (view->desktop->probe.target == view)
        view->desktop->probe.target = NULL;
    if (view->trace_commit.notify)
        wl_list_remove(&view->trace_commit.link);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->fullscreen.link);
    wl_list_remove(&view->maximize.link);
    wl_list_remove(&view->minimize.link);
    wl_list_remove(&view->move.link);
    wl_list_remove(&view->resize.link);
    wl_list_remove(&view->title.link);
    wl_list_remove(&view->app_id.link);
    if (view->decoration) {
        wl_list_remove(&view->decoration_mode.link);
        wl_list_remove(&view->decoration_destroy.link);
    }
    remove_task(view);
    wlr_scene_node_destroy(&view->tree->node);
    wl_list_remove(&view->destroy.link);
    free(view);
}

static void view_fullscreen(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, fullscreen);
    if (view->toplevel->base->initialized) {
        set_fullscreen(view, view->toplevel->requested.fullscreen);
        if (view->desktop->full == view && view->toplevel->base->surface->mapped)
            focus_view(view->desktop, view);
        wlr_xdg_surface_schedule_configure(view->toplevel->base);
    }
}

static void view_maximize(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, maximize);
    if (!view->toplevel->base->initialized)
        return;
    set_maximized(view, view->toplevel->requested.maximized);
    wlr_xdg_surface_schedule_configure(view->toplevel->base);
}

static void view_minimize(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, minimize);
    set_minimized(view, true);
}

static bool valid_grab(struct View *view, struct wlr_seat_client *client, uint32_t serial) {
    struct wlr_seat *seat = view->desktop->seat;
    struct wlr_surface *origin = seat->pointer_state.focused_surface;
    // Client-side chrome may use subsurfaces. Require the same toplevel
    // and the live implicit grab that produced the request's serial.
    return client && client->seat == seat && seat->pointer_state.focused_client == client &&
        origin && wlr_surface_get_root_surface(origin) == view->toplevel->base->surface &&
        wlr_seat_validate_pointer_grab_serial(seat, origin, serial);
}

static void view_move(struct wl_listener *listener, void *data) {
    struct View *view = wl_container_of(listener, view, move);
    struct wlr_xdg_toplevel_move_event *event = data;
    if (valid_grab(view, event->seat, event->serial))
        begin_grab(view, 0);
}

static void view_resize(struct wl_listener *listener, void *data) {
    struct View *view = wl_container_of(listener, view, resize);
    struct wlr_xdg_toplevel_resize_event *event = data;
    if (event->edges && valid_grab(view, event->seat, event->serial))
        begin_grab(view, event->edges);
}

static void new_view(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, toplevel);
    struct wlr_xdg_toplevel *toplevel = data;
    struct View *view = calloc(1, sizeof(*view));
    if (!view) {
        wl_resource_post_no_memory(toplevel->resource);
        return;
    }
    view->desktop = desktop;
    view->toplevel = toplevel;
    view->background = !desktop->terminal &&
        wl_resource_get_client(toplevel->resource) == desktop->terminal_child.connection;
    view->tree = wlr_scene_tree_create(view->background ? desktop->background : desktop->windows);
    view->content = view->tree ? wlr_scene_xdg_surface_create(view->tree, toplevel->base) : NULL;
    if (!view->content) {
        if (view->tree)
            wlr_scene_node_destroy(&view->tree->node);
        free(view);
        wl_resource_post_no_memory(toplevel->resource);
        return;
    }
    view->tree->node.data = view;
    toplevel->base->data = view->content;
    view->content->node.data = view;
    if (view->background)
        desktop->terminal = view;
    struct wlr_surface *surface = toplevel->base->surface;
    if (desktop->probe.rows)
        subscribe(&surface->events.client_commit, &view->trace_commit, probe_commit);
    subscribe(&surface->events.commit, &view->commit, view_commit);
    subscribe(&surface->events.map, &view->map, view_map);
    subscribe(&surface->events.unmap, &view->unmap, view_unmap);
    subscribe(&toplevel->events.destroy, &view->destroy, view_destroy);
    subscribe(&toplevel->events.request_fullscreen, &view->fullscreen, view_fullscreen);
    subscribe(&toplevel->events.request_maximize, &view->maximize, view_maximize);
    subscribe(&toplevel->events.request_minimize, &view->minimize, view_minimize);
    subscribe(&toplevel->events.request_move, &view->move, view_move);
    subscribe(&toplevel->events.request_resize, &view->resize, view_resize);
    subscribe(&toplevel->events.set_title, &view->title, title_changed);
    subscribe(&toplevel->events.set_app_id, &view->app_id, app_id_changed);
}

static void retire_popup_watch(struct PendingPopup *pending) {
    wl_list_remove(&pending->commit.link);
    wl_list_remove(&pending->destroy.link);
    free(pending);
}

static void discard_popup(struct wl_listener *listener, void *data) {
    (void)data;
    struct PendingPopup *pending = wl_container_of(listener, pending, destroy);
    retire_popup_watch(pending);
}

static void configure_popup(struct wl_listener *listener, void *data) {
    (void)data;
    struct PendingPopup *pending = wl_container_of(listener, pending, commit);
    struct wlr_xdg_popup *popup = pending->popup;
    if (!popup->base->initial_commit)
        return;
    struct Panel *panel = &pending->desktop->panel;
    retire_popup_watch(pending);

    // A layer-shell client can assign the parent after get_popup. By the
    // initial commit, the XDG role is initialized and that parent is known.
    struct wlr_xdg_surface *parent = popup->parent ? wlr_xdg_surface_try_from_wlr_surface(popup->parent) : NULL;
    struct wlr_scene_tree *tree = parent ? parent->data : NULL;
    if (!tree && panel->surface && popup->parent == panel->surface->surface)
        tree = panel->scene->tree;
    if (!tree) {
        wlr_xdg_popup_destroy(popup);
        return;
    }
    popup->base->data = wlr_scene_xdg_surface_create(tree, popup->base);
    if (!popup->base->data) {
        wl_resource_post_no_memory(popup->resource);
        return;
    }
    wlr_xdg_surface_schedule_configure(popup->base);
}

static void new_popup(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, popup);
    struct wlr_xdg_popup *popup = data;
    struct PendingPopup *pending = calloc(1, sizeof(*pending));
    if (!pending) {
        wl_resource_post_no_memory(popup->resource);
        return;
    }
    pending->desktop = desktop;
    pending->popup = popup;
    subscribe(&popup->base->surface->events.commit, &pending->commit, configure_popup);
    subscribe(&popup->events.destroy, &pending->destroy, discard_popup);
}

static void panel_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, panel.commit);
    if (desktop->panel.surface->initial_commit || desktop->panel.surface->current.committed)
        arrange(desktop);
}

static void panel_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, panel.map);
    arrange(desktop);
}

static void panel_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, panel.unmap);
    arrange(desktop);
}

static void panel_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, panel.destroy);
    struct Panel *panel = &desktop->panel;
    wl_list_remove(&panel->commit.link);
    wl_list_remove(&panel->map.link);
    wl_list_remove(&panel->unmap.link);
    wl_list_remove(&panel->destroy.link);
    panel->surface = NULL;
    panel->scene = NULL;
    arrange(desktop);
}

static void new_panel(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, layer);
    struct wlr_layer_surface_v1 *surface = data;
    struct Panel *panel = &desktop->panel;
    if (panel->surface || (surface->output && surface->output != desktop->output)) {
        wlr_layer_surface_v1_destroy(surface);
        return;
    }
    surface->output = desktop->output;
    panel->scene = wlr_scene_layer_surface_v1_create(desktop->panels, surface);
    if (!panel->scene) {
        wl_resource_post_no_memory(surface->resource);
        return;
    }
    panel->surface = surface;
    subscribe(&surface->surface->events.commit, &panel->commit, panel_commit);
    subscribe(&surface->surface->events.map, &panel->map, panel_map);
    subscribe(&surface->surface->events.unmap, &panel->unmap, panel_unmap);
    subscribe(&surface->events.destroy, &panel->destroy, panel_destroy);
    arrange(desktop);
}

static bool visible_global(const struct wl_client *client, const struct wl_global *global,
                           void *data) {
    const struct Desktop *desktop = data;
    if (global == desktop->layer_shell->global || global == desktop->tasks->global)
        return client == desktop->panel_child.connection;
    return true;
}

static void finish_frame(void *opaque) {
    struct Desktop *desktop = opaque;
    struct FrameProbe *probe = &desktop->probe;
    if (desktop->native) {
        const struct NativeFrameTiming timing = native_frame_timing(desktop->native);
        if (timing.retired)
            desktop->last_frame_timing = timing;
        if (probe->awaiting && timing.retired) {
            probe->submitted.output = timing;
            probe->rows[probe->count++] = probe->submitted;
        }
        probe->awaiting = false;
    }
    struct timespec now;
    if (!clock_gettime(CLOCK_MONOTONIC, &now))
        wlr_scene_output_send_frame_done(desktop->scene_output, &now);
}

static void frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, frame);
    if (desktop->native && native_frame_pending(desktop->native))
        return;

    struct FrameProbe *probe = &desktop->probe;
    // A frame retired while parking has no visible feedback after resume.
    probe->awaiting = false;
    const bool sample = probe->target && probe->pending.uploaded && probe->count < probe->capacity;
    const uint64_t key_frame_start = desktop->key_forwards ? probe_clock() : 0;
    const uint64_t key_frame_cpu = key_frame_start ? clock_sample(CLOCK_THREAD_CPUTIME_ID) : 0;
    const bool delay_present = desktop->game_frame_delay && desktop->focus &&
        !strcmp(desktop->focus->toplevel->app_id ?: "", "org.tunix.GameLatency");
    if (desktop->native)
        native_begin_frame(desktop->native, sample || key_frame_start, delay_present);
    if (!wlr_scene_output_commit(desktop->scene_output, NULL)) {
        wlr_log(WLR_ERROR, "Desktop frame submission failed");
        return;
    }
    const bool pending = desktop->native && native_frame_pending(desktop->native);
    if (sample && desktop->native && (pending || native_frame_timing(desktop->native).retired)) {
        probe->submitted = probe->pending;
        probe->awaiting = true;
        probe->target = NULL;
    }
    if (delay_present && !desktop->native) {
        const struct timespec delay = {.tv_nsec = 8000000};
        nanosleep(&delay, NULL);
    }
    if (key_frame_start) {
        desktop->last_frame_start = key_frame_start;
        desktop->last_frame_end = probe_clock();
        const uint64_t cpu_end = key_frame_cpu ? clock_sample(CLOCK_THREAD_CPUTIME_ID) : 0;
        desktop->last_frame_cpu = cpu_end >= key_frame_cpu ? cpu_end - key_frame_cpu : 0;
        desktop->last_frame_timing = native_frame_timing(desktop->native);
    }
    if (!pending && (!desktop->native || native_publish(desktop->native)))
        finish_frame(desktop);
}

static void output_mode(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, mode);
    struct wlr_output_event_request_state *request = data;
    if (wlr_output_commit_state(desktop->output, request->state))
        arrange(desktop);
}

static void output_committed(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, committed);
    const struct wlr_output_event_commit *event = data;
    if (event->state->committed & WLR_OUTPUT_STATE_MODE)
        arrange(desktop);
    if (desktop->scene_output && desktop->output->enabled &&
        (event->state->committed & WLR_OUTPUT_STATE_ENABLED)) {
        wlr_damage_ring_add_whole(&desktop->scene_output->damage_ring);
        wlr_output_schedule_frame(desktop->output);
    }
}

static void disconnect_output(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, output_destroy);
    wl_list_remove(&desktop->frame.link);
    wl_list_remove(&desktop->mode.link);
    wl_list_remove(&desktop->committed.link);
    wl_list_remove(&desktop->output_destroy.link);
    desktop->output = NULL;
    wl_display_terminate(desktop->display);
}

#include "input.h"

struct AppearanceBinding {
    struct Desktop *desktop;
    struct wl_resource *resource;
    struct wl_list link;
};

static void send_panel_theme(struct Desktop *desktop, struct wl_resource *resource) {
    const enum appearance_theme theme = desktop->appearance.panel;
    char path[PATH_MAX] = "";
    if (theme != APPEARANCE_DEFAULT) {
        snprintf(path, sizeof(path), "/usr/share/tunix-appearance/waybar-%s.css", appearance_theme_id(theme));
        if (access(path, R_OK))
            path[0] = 0;
    }
    tunix_appearance_v1_send_panel_theme(resource, path);
}

static void send_desktop_style(struct Desktop *desktop, struct wl_resource *resource) {
    if (wl_resource_get_version(resource) >= TUNIX_APPEARANCE_V1_DESKTOP_STYLE_SINCE_VERSION)
        tunix_appearance_v1_send_desktop_style(resource, desktop->appearance.style, desktop->appearance.accent);
}

static void reload_appearance(void *data) {
    struct Desktop *desktop = data;
    desktop->appearance_reload = NULL;
    const struct appearance_themes previous = desktop->appearance;
    desktop->appearance = appearance_get_themes();
    const bool style_changed = previous.style != desktop->appearance.style ||
                               previous.accent != desktop->appearance.accent;
    if (style_changed || desktop->appearance.frame != previous.frame) {
        const int old_border = desktop->decor_theme.border;
        const int old_title = desktop->decor_theme.title_height;
        load_decoration_theme(desktop);
        const bool metrics_changed = old_border != desktop->decor_theme.border ||
                                     old_title != desktop->decor_theme.title_height;
        if (metrics_changed)
            end_grab(desktop);
        if (desktop->full)
            desktop->full->title_width = 0;
        if (desktop->output) {
            struct wlr_scene_node *node;
            wl_list_for_each(node, &desktop->windows->children, link) {
                struct View *view = node->data;
                if (view && view->toplevel->base->initialized) {
                    view->title_width = 0;
                    layout_view(view, metrics_changed);
                }
            }
        }
    }
    struct AppearanceBinding *binding;
    wl_list_for_each(binding, &desktop->appearance_bindings, link) {
        struct wl_resource *resource = binding->resource;
        struct wl_client *client = wl_resource_get_client(resource);
        if (client == desktop->terminal_child.connection)
            tunix_appearance_v1_send_reload_terminal(resource);
        if (client == desktop->panel_child.connection && desktop->appearance.panel != previous.panel)
            send_panel_theme(desktop, resource);
        if (style_changed)
            send_desktop_style(desktop, resource);
    }
}

static void request_appearance_reload(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    const struct AppearanceBinding *binding = wl_resource_get_user_data(resource);
    struct Desktop *desktop = binding->desktop;
    if (!desktop->appearance_reload)
        desktop->appearance_reload = wl_event_loop_add_idle(wl_display_get_event_loop(desktop->display),
                                                             reload_appearance, desktop);
}

static void destroy_appearance(struct wl_client *client, struct wl_resource *resource) {
    (void)client;
    wl_resource_destroy(resource);
}

static void release_appearance(struct wl_resource *resource) {
    struct AppearanceBinding *binding = wl_resource_get_user_data(resource);
    wl_list_remove(&binding->link);
    free(binding);
}

static void bind_appearance(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    static const struct tunix_appearance_v1_interface interface = {
        .destroy = destroy_appearance, .reload = request_appearance_reload,
    };
    struct Desktop *desktop = data;
    struct AppearanceBinding *binding = calloc(1, sizeof(*binding));
    if (!binding) {
        wl_client_post_no_memory(client);
        return;
    }
    struct wl_resource *resource = wl_resource_create(client, &tunix_appearance_v1_interface, version, id);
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

static void child_disconnect(struct wl_listener *listener, void *data) {
    (void)data;
    struct Child *child = wl_container_of(listener, child, destroy);
    wl_list_remove(&child->destroy.link);
    child->connection = NULL;
}

static bool launch(struct Desktop *desktop, struct Child *child, const char *path,
                   const char *argument, const sigset_t *restore) {
    int socket[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, socket))
        return false;
    child->connection = wl_client_create(desktop->display, socket[0]);
    if (!child->connection) {
        close(socket[0]);
        close(socket[1]);
        return false;
    }
    child->destroy.notify = child_disconnect;
    wl_client_add_destroy_listener(child->connection, &child->destroy);
    child->pid = fork();
    if (!child->pid) {
        close(socket[0]);
        char number[32];
        snprintf(number, sizeof(number), "%d", socket[1]);
        if (sigprocmask(SIG_SETMASK, restore, NULL) || fcntl(socket[1], F_SETFD, 0) ||
            setenv("WAYLAND_SOCKET", number, 1))
            _exit(126);
        execl(path, path, argument, NULL);
        _exit(127);
    }
    close(socket[1]);
    if (child->pid >= 0)
        return true;
    wl_client_destroy(child->connection);
    return false;
}

static int restart_panel(void *data) {
    struct Desktop *desktop = data;
    if (launch(desktop, &desktop->panel_child, desktop->panel_path, NULL, &desktop->child_mask))
        wlr_log(WLR_DEBUG, "Desktop panel launched pid=%d", desktop->panel_child.pid);
    else
        wl_event_source_timer_update(desktop->panel_retry, 1000);
    return 0;
}

static int stop(int signal, void *data) {
    (void)signal;
    wl_display_terminate(data);
    return 0;
}

static int reap(int signal, void *data) {
    (void)signal;
    struct Desktop *desktop = data;
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == desktop->panel_child.pid) {
            desktop->panel_child.pid = -1;
            if (desktop->panel_child.connection)
                wl_client_destroy(desktop->panel_child.connection);
            // Coalesce successive crashes so a broken panel cannot starve
            // the terminal and other clients.
            wl_event_source_timer_update(desktop->panel_retry, 1000);
        }
        if (pid == desktop->terminal_child.pid) {
            desktop->terminal_child.pid = -1;
            desktop->status = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
            wl_display_terminate(desktop->display);
        }
    }
    return 0;
}

static bool private_runtime(void) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || *runtime != '/')
        return false;
    int fd = open(runtime, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat dir;
    const bool valid = !fstat(fd, &dir) && dir.st_uid == geteuid() && (dir.st_mode & 0777) == 0700;
    close(fd);
    return valid;
}

int main(int argc, char **argv) {
    const char *socket = NULL, *panel = NULL;
    bool direct = false, accelerated = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc)
            socket = argv[++i];
        else if (!strcmp(argv[i], "--panel") && i + 1 < argc && argv[i + 1][0] == '/')
            panel = argv[++i];
        else if (!strcmp(argv[i], "--local-session"))
            direct = true;
        else if (!strcmp(argv[i], "--gpu"))
            accelerated = true;
        else {
            fputs("usage: tunix-desktop [--local-session [--gpu]] [--socket NAME] [--panel /path/to/program]\n", stderr);
            return 2;
        }
    }
    if (accelerated && !direct)
        return 2;
    if (!private_runtime()) {
        fputs("tunix-desktop: private XDG_RUNTIME_DIR required\n", stderr);
        return 1;
    }
    setlocale(LC_CTYPE, "");
    wlr_log_init(getenv("TUNIX_DESKTOP_DEBUG") ? WLR_DEBUG : WLR_ERROR, NULL);
    struct Desktop desktop = {.terminal_child.pid = -1, .panel_child.pid = -1, .status = 1};
    // The Wayland timers and renderer can start threads. All must inherit
    // the blocked signals so the event-loop waiters are their sole consumers.
    const struct sigaction child = {.sa_handler = SIG_DFL};
    sigset_t blocked;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGCHLD);
    if (sigaction(SIGCHLD, &child, NULL) || sigprocmask(SIG_BLOCK, &blocked, &desktop.child_mask))
        return 1;
    wl_list_init(&desktop.appearance_bindings);
    desktop.display = wl_display_create();
    if (!desktop.display)
        return 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(desktop.display);
    struct wl_event_source *interrupt = NULL, *terminate = NULL, *children = NULL;
    struct wlr_output_layout *layout = NULL;
    bool key_trace_ready = true;
    const char *limit = direct ? getenv("TUNIX_KEY_TRACE") : NULL;
    if (limit) {
        char *end;
        const unsigned long count = strtoul(limit, &end, 10);
        if (*end || !count || count > SIZE_MAX / sizeof(*desktop.key_forwards))
            key_trace_ready = false;
        else {
            desktop.key_forwards = calloc(count, sizeof(*desktop.key_forwards));
            key_trace_ready = desktop.key_forwards != NULL;
            desktop.key_capacity = count;
        }
    }
    const bool tracing = !direct || init_probe(&desktop.probe, getenv("TUNIX_W9_TRACE"));
    desktop.native = direct ? native_create(desktop.display, accelerated) : NULL;
    if (desktop.native && desktop.key_forwards) {
        desktop.game_frame_delay = getenv("TUNIX_P0_FRAME_DELAY") != NULL;
        desktop.key_flush = getenv("TUNIX_KEY_FLUSH") != NULL;
        native_trace_input(desktop.native, true, desktop.key_flush ? flush_key_batch : NULL, &desktop);
    }
    struct wlr_backend *backend = desktop.native ? native_backend(desktop.native) :
        direct ? NULL : wlr_wl_backend_create(loop, NULL);
    struct wlr_renderer *renderer = desktop.native ? native_renderer(desktop.native) : wlr_pixman_renderer_create();
    struct wlr_allocator *allocator = desktop.native ? native_allocator(desktop.native) :
        backend && renderer ? wlr_allocator_autocreate(backend, renderer) : NULL;
    if (!key_trace_ready || !tracing || !allocator || !renderer || !wlr_renderer_init_wl_shm(renderer, desktop.display) ||
        !wlr_compositor_create(desktop.display, 6, renderer) ||
        !wlr_subcompositor_create(desktop.display) || !wlr_data_device_manager_create(desktop.display))
        goto done;

    desktop.scene = wlr_scene_create();
    struct wlr_scene_tree *root = desktop.scene ? &desktop.scene->tree : NULL;
    if (!root)
        goto done;
    desktop.background = wlr_scene_tree_create(root);
    desktop.windows = wlr_scene_tree_create(root);
    desktop.panels = wlr_scene_tree_create(root);
    desktop.fullscreen = wlr_scene_tree_create(root);
    const float black[4] = {0, 0, 0, 1};
    desktop.blank = desktop.fullscreen ? wlr_scene_rect_create(desktop.fullscreen, 1, 1, black) : NULL;
    struct wlr_xdg_shell *xdg = wlr_xdg_shell_create(desktop.display, 3);
    desktop.layer_shell = wlr_layer_shell_v1_create(desktop.display, 4);
    desktop.decorations = wlr_xdg_decoration_manager_v1_create(desktop.display);
    desktop.tasks = wlr_foreign_toplevel_manager_v1_create(desktop.display);
    desktop.appearance = appearance_get_themes();
    load_decoration_theme(&desktop);
    layout = wlr_output_layout_create(desktop.display);
    if (!desktop.background || !desktop.windows || !desktop.panels || !desktop.blank ||
        !xdg || !desktop.layer_shell || !desktop.tasks || !desktop.decorations || !layout ||
        !wlr_xdg_output_manager_v1_create(desktop.display, layout) || !start_input(&desktop, backend, layout))
        goto done;
    wl_display_set_global_filter(desktop.display, visible_global, &desktop);
    subscribe(&desktop.decorations->events.new_toplevel_decoration, &desktop.new_decoration, new_decoration);
    subscribe(&xdg->events.new_toplevel, &desktop.toplevel, new_view);
    subscribe(&xdg->events.new_popup, &desktop.popup, new_popup);
    subscribe(&desktop.layer_shell->events.new_surface, &desktop.layer, new_panel);
    subscribe(&desktop.seat->events.request_set_selection, &desktop.selection, request_selection);
    if (!wlr_backend_start(backend))
        goto done;
    desktop.output = direct ? native_output(desktop.native) : wlr_wl_output_create(backend);
    if (!desktop.output || !wlr_output_init_render(desktop.output, allocator, renderer))
        goto done;
    if (!direct) {
        wlr_wl_output_set_title(desktop.output, "Tunix Virtual VT desktop");
        wlr_wl_output_set_app_id(desktop.output, "tunix-desktop");
    }
    // The native output only commits its lease buffer. The software cursor
    // and other scene nodes must render into that buffer before each present.
    if (direct)
        wlr_output_lock_attach_render(desktop.output, true);
    wlr_output_lock_software_cursors(desktop.output, true);
    subscribe(&desktop.output->events.destroy, &desktop.output_destroy, disconnect_output);
    subscribe(&desktop.output->events.frame, &desktop.frame, frame);
    subscribe(&desktop.output->events.request_state, &desktop.mode, output_mode);
    subscribe(&desktop.output->events.commit, &desktop.committed, output_committed);
    struct wlr_output_state mode;
    wlr_output_state_init(&mode);
    wlr_output_state_set_enabled(&mode, true);
    if (!direct)
        wlr_output_state_set_custom_mode(&mode, 960, 600, 0);
    const bool enabled = direct ? native_enable(desktop.native) :
                                 wlr_output_commit_state(desktop.output, &mode);
    wlr_output_state_finish(&mode);
    if (!enabled || !wlr_output_layout_add(layout, desktop.output, 0, 0))
        goto done;
    desktop.scene_output = wlr_scene_output_create(desktop.scene, desktop.output);
    if (!desktop.scene_output)
        goto done;
    if (direct)
        native_on_retired(desktop.native, finish_frame, &desktop);
    arrange(&desktop);
    if (direct && !native_publish(desktop.native))
        goto done;

    if (socket) {
        if (wl_display_add_socket(desktop.display, socket))
            goto done;
    } else if (!(socket = wl_display_add_socket_auto(desktop.display))) {
        goto done;
    }
    if (!wl_global_create(desktop.display, &tunix_appearance_v1_interface, 2, &desktop, bind_appearance))
        goto done;
    if (!(interrupt = wl_event_loop_add_signal(loop, SIGINT, stop, desktop.display)) ||
        !(terminate = wl_event_loop_add_signal(loop, SIGTERM, stop, desktop.display)) ||
        !(children = wl_event_loop_add_signal(loop, SIGCHLD, reap, &desktop)) ||
        setenv("WAYLAND_DISPLAY", socket, 1) || setenv("XCURSOR_THEME", "Vimix-cursors", 0) ||
        setenv("XCURSOR_SIZE", "24", 0) ||
        !launch(&desktop, &desktop.terminal_child, "/usr/bin/tvvt", "--desktop-background", &desktop.child_mask))
        goto done;
    if (panel) {
        desktop.panel_path = panel;
        desktop.panel_retry = wl_event_loop_add_timer(loop, restart_panel, &desktop);
        if (desktop.panel_retry)
            restart_panel(&desktop);
    }
    desktop.status = 0;
    wlr_log(WLR_DEBUG, "Desktop compositor launched pid=%d", getpid());
    printf("Tunix %s desktop ready on %s\n", direct ? "native" : "nested", socket);
    fflush(stdout);
    wl_display_run(desktop.display);
done:
    wlr_log(WLR_DEBUG, "Desktop retiring signal and process watchers");
    // Tunix signal sources own waiters. Retire them before their event loop.
    if (children)
        wl_event_source_remove(children);
    if (terminate)
        wl_event_source_remove(terminate);
    if (interrupt)
        wl_event_source_remove(interrupt);
    if (desktop.panel_retry)
        wl_event_source_remove(desktop.panel_retry);
    if (desktop.appearance_reload)
        wl_event_source_remove(desktop.appearance_reload);
    wlr_log(WLR_DEBUG, "Desktop disconnecting clients");
    wl_display_destroy_clients(desktop.display);
    wl_display_set_global_filter(desktop.display, NULL, NULL);
    if (desktop.toplevel.notify) {
        wl_list_remove(&desktop.toplevel.link);
        wl_list_remove(&desktop.popup.link);
        wl_list_remove(&desktop.layer.link);
        wl_list_remove(&desktop.new_decoration.link);
        wl_list_remove(&desktop.selection.link);
    }
    stop_input(&desktop);
    wlr_log(WLR_DEBUG, "Desktop retiring output backend");
    if (desktop.native && native_failed(desktop.native))
        desktop.status = 1;
    if (backend)
        wlr_backend_destroy(backend);
    if (desktop.cursor)
        wlr_cursor_destroy(desktop.cursor);
    // This also retires xdg-output before the display's final listener pass.
    wlr_output_layout_destroy(layout);
    if (desktop.theme)
        wlr_xcursor_manager_destroy(desktop.theme);
    if (desktop.scene)
        wlr_scene_node_destroy(&desktop.scene->tree.node);
    if (allocator && !direct)
        wlr_allocator_destroy(allocator);
    wlr_log(WLR_DEBUG, "Desktop retiring Wayland display");
    wl_display_destroy(desktop.display);
    if (renderer)
        wlr_renderer_destroy(renderer);
    if (desktop.title_font)
        FT_Done_Face(desktop.title_font);
    if (desktop.fonts)
        FT_Done_FreeType(desktop.fonts);
    for (size_t i = 0; i < desktop.key_count; ++i) {
        const struct KeyForward *key = &desktop.key_forwards[i];
        fprintf(stdout, "W9KEY %zu %u %llu %llu %llu %llu %llu %llu %llu %llu %llu\n",
                i + 1, key->code, (unsigned long long)key->ns, (unsigned long long)key->received,
                (unsigned long long)key->flushing, (unsigned long long)key->frame_start,
                (unsigned long long)key->frame_end, (unsigned long long)key->frame_cpu,
                (unsigned long long)key->timing.present, (unsigned long long)key->timing.exported,
                (unsigned long long)key->timing.retired);
    }
    free(desktop.key_forwards);
    finish_probe(&desktop.probe);
    if (desktop.status)
        fputs("tunix-desktop: session failed\n", stderr);
    return desktop.status;
}
