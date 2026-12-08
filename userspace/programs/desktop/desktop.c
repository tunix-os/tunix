// Nested desktop built on wlroots. Physical seat and scanout admission belong
// to a backend, independently of the terminal, panel and window roles here.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <xkbcommon/xkbcommon.h>

struct Desktop;

struct Child {
    pid_t pid;
    struct wl_client *connection;
    struct wl_listener destroy;
};

struct View {
    struct Desktop *desktop;
    struct wlr_xdg_toplevel *toplevel;
    struct wlr_scene_tree *tree;
    bool background;
    struct wl_listener commit, map, unmap, destroy, fullscreen;
};

struct Panel {
    struct wlr_layer_surface_v1 *surface;
    struct wlr_scene_layer_surface_v1 *scene;
    struct wl_listener commit, map, unmap, destroy;
};

struct Desktop {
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
    struct View *terminal, *focus, *full;
    struct Panel panel;
    struct Child terminal_child, panel_child;
    struct wlr_box usable;
    struct wl_listener frame, mode, output_destroy, toplevel, popup, layer, input;
    struct wl_listener motion, absolute, button, axis, pointer_frame, set_cursor, set_shape;
    int status;
};

static void subscribe(struct wl_signal *signal, struct wl_listener *listener,
                   wl_notify_func_t notify) {
    listener->notify = notify;
    wl_signal_add(signal, listener);
}

static void focus_view(struct Desktop *desktop, struct View *view) {
    if (desktop->focus != view) {
        if (desktop->focus)
            wlr_xdg_toplevel_set_activated(desktop->focus->toplevel, false);
        desktop->focus = view;
        if (view)
            wlr_xdg_toplevel_set_activated(view->toplevel, true);
    }
    if (!view) {
        wlr_seat_keyboard_notify_clear_focus(desktop->seat);
        return;
    }
    if (!view->background)
        wlr_scene_node_raise_to_top(&view->tree->node);
    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(desktop->seat);
    if (keyboard)
        wlr_seat_keyboard_notify_enter(desktop->seat, view->toplevel->base->surface,
            keyboard->keycodes, keyboard->num_keycodes, &keyboard->modifiers);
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
        wlr_xdg_toplevel_set_size(desktop->full->toplevel, bounds.width, bounds.height);
}

static void place_window(struct View *view) {
    const struct wlr_box box = view->desktop->usable;
    wlr_scene_node_set_position(&view->tree->node, box.x + box.width / 6, box.y + box.height / 6);
    wlr_xdg_toplevel_set_size(view->toplevel, box.width * 2 / 3, box.height * 2 / 3);
}

static void set_fullscreen(struct View *view, bool active) {
    struct Desktop *desktop = view->desktop;
    if (view->background || (desktop->full == view) == active)
        return;
    if (active && desktop->full)
        set_fullscreen(desktop->full, false);
    desktop->full = active ? view : NULL;
    wlr_scene_node_reparent(&view->tree->node, active ? desktop->fullscreen : desktop->windows);
    wlr_xdg_toplevel_set_fullscreen(view->toplevel, active);
    if (active)
        wlr_scene_node_set_position(&view->tree->node, 0, 0);
    else
        place_window(view);
    arrange(desktop);
}

static void view_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, commit);
    if (!view->toplevel->base->initial_commit)
        return;
    if (view->background)
        arrange(view->desktop);
    else if (view->toplevel->requested.fullscreen)
        set_fullscreen(view, true);
    else
        place_window(view);
}

static void view_map(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, map);
    if ((!view->desktop->full || view->desktop->full == view) &&
        (!view->background || !view->desktop->focus))
        focus_view(view->desktop, view);
}

static void view_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, unmap);
    struct Desktop *desktop = view->desktop;
    if (desktop->full == view) {
        desktop->full = NULL;
        wlr_scene_node_reparent(&view->tree->node, desktop->windows);
        arrange(desktop);
    }
    if (desktop->focus != view)
        return;
    struct wlr_scene_node *node;
    wl_list_for_each_reverse(node, &desktop->windows->children, link) {
        struct View *other = node->data;
        if (other && other != view && other->toplevel->base->surface->mapped) {
            focus_view(desktop, other);
            return;
        }
    }
    focus_view(desktop, !view->background && desktop->terminal &&
        desktop->terminal->toplevel->base->surface->mapped ? desktop->terminal : NULL);
}

static void view_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct View *view = wl_container_of(listener, view, destroy);
    if (view->desktop->terminal == view)
        view->desktop->terminal = NULL;
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->fullscreen.link);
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
    view->tree = wlr_scene_xdg_surface_create(view->background ? desktop->background : desktop->windows,
                                               toplevel->base);
    if (!view->tree) {
        free(view);
        wl_resource_post_no_memory(toplevel->resource);
        return;
    }
    view->tree->node.data = view;
    toplevel->base->data = view->tree;
    if (view->background)
        desktop->terminal = view;
    struct wlr_surface *surface = toplevel->base->surface;
    subscribe(&surface->events.commit, &view->commit, view_commit);
    subscribe(&surface->events.map, &view->map, view_map);
    subscribe(&surface->events.unmap, &view->unmap, view_unmap);
    subscribe(&toplevel->events.destroy, &view->destroy, view_destroy);
    subscribe(&toplevel->events.request_fullscreen, &view->fullscreen, view_fullscreen);
}

static void new_popup(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_xdg_popup *popup = data;
    struct wlr_xdg_surface *parent = popup->parent ? wlr_xdg_surface_try_from_wlr_surface(popup->parent) : NULL;
    if (parent && parent->data)
        popup->base->data = wlr_scene_xdg_surface_create(parent->data, popup->base);
    wlr_xdg_surface_schedule_configure(popup->base);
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
    return global != desktop->layer_shell->global || client == desktop->panel_child.connection;
}

static void frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, frame);
    if (!wlr_scene_output_commit(desktop->scene_output, NULL))
        return;
    struct timespec now;
    if (!clock_gettime(CLOCK_MONOTONIC, &now))
        wlr_scene_output_send_frame_done(desktop->scene_output, &now);
}

static void output_mode(struct wl_listener *listener, void *data) {
    struct Desktop *desktop = wl_container_of(listener, desktop, mode);
    struct wlr_output_event_request_state *request = data;
    if (wlr_output_commit_state(desktop->output, request->state))
        arrange(desktop);
}

static void disconnect_output(struct wl_listener *listener, void *data) {
    (void)data;
    struct Desktop *desktop = wl_container_of(listener, desktop, output_destroy);
    wl_list_remove(&desktop->frame.link);
    wl_list_remove(&desktop->mode.link);
    wl_list_remove(&desktop->output_destroy.link);
    desktop->output = NULL;
    wl_display_terminate(desktop->display);
}

#include "input.h"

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
        if (pid == desktop->panel_child.pid)
            desktop->panel_child.pid = -1;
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
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc)
            socket = argv[++i];
        else if (!strcmp(argv[i], "--panel") && i + 1 < argc && argv[i + 1][0] == '/')
            panel = argv[++i];
        else {
            fputs("usage: tunix-desktop [--socket NAME] [--panel /path/to/program]\n", stderr);
            return 2;
        }
    }
    if (!private_runtime()) {
        fputs("tunix-desktop: private XDG_RUNTIME_DIR required\n", stderr);
        return 1;
    }
    struct Desktop desktop = {.terminal_child.pid = -1, .panel_child.pid = -1, .status = 1};
    desktop.display = wl_display_create();
    if (!desktop.display)
        return 1;
    struct wl_event_loop *loop = wl_display_get_event_loop(desktop.display);
    struct wl_event_source *interrupt = NULL, *terminate = NULL, *children = NULL;
    struct wlr_backend *backend = wlr_wl_backend_create(loop, NULL);
    struct wlr_renderer *renderer = wlr_pixman_renderer_create();
    struct wlr_allocator *allocator = backend && renderer ? wlr_allocator_autocreate(backend, renderer) : NULL;
    if (!allocator || !wlr_renderer_init_wl_shm(renderer, desktop.display) ||
        !wlr_compositor_create(desktop.display, 6, renderer) ||
        !wlr_subcompositor_create(desktop.display))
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
    struct wlr_output_layout *layout = wlr_output_layout_create(desktop.display);
    if (!desktop.background || !desktop.windows || !desktop.panels || !desktop.blank ||
        !xdg || !desktop.layer_shell || !layout || !start_input(&desktop, backend, layout))
        goto done;
    wl_display_set_global_filter(desktop.display, visible_global, &desktop);
    subscribe(&xdg->events.new_toplevel, &desktop.toplevel, new_view);
    subscribe(&xdg->events.new_popup, &desktop.popup, new_popup);
    subscribe(&desktop.layer_shell->events.new_surface, &desktop.layer, new_panel);
    if (!wlr_backend_start(backend))
        goto done;
    desktop.output = wlr_wl_output_create(backend);
    if (!desktop.output || !wlr_output_init_render(desktop.output, allocator, renderer))
        goto done;
    wlr_wl_output_set_title(desktop.output, "Tunix Virtual VT desktop");
    wlr_wl_output_set_app_id(desktop.output, "tunix-desktop");
    // The nested pixman output includes the cursor. The parent hides its own.
    wlr_output_lock_software_cursors(desktop.output, true);
    subscribe(&desktop.output->events.destroy, &desktop.output_destroy, disconnect_output);
    subscribe(&desktop.output->events.frame, &desktop.frame, frame);
    subscribe(&desktop.output->events.request_state, &desktop.mode, output_mode);
    struct wlr_output_state mode;
    wlr_output_state_init(&mode);
    wlr_output_state_set_enabled(&mode, true);
    wlr_output_state_set_custom_mode(&mode, 960, 600, 0);
    const bool enabled = wlr_output_commit_state(desktop.output, &mode);
    wlr_output_state_finish(&mode);
    if (!enabled || !wlr_output_layout_add(layout, desktop.output, 0, 0))
        goto done;
    desktop.scene_output = wlr_scene_output_create(desktop.scene, desktop.output);
    if (!desktop.scene_output)
        goto done;
    arrange(&desktop);

    if (socket) {
        if (wl_display_add_socket(desktop.display, socket))
            goto done;
    } else if (!(socket = wl_display_add_socket_auto(desktop.display))) {
        goto done;
    }
    sigset_t blocked, restore;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &blocked, &restore) ||
        !(interrupt = wl_event_loop_add_signal(loop, SIGINT, stop, desktop.display)) ||
        !(terminate = wl_event_loop_add_signal(loop, SIGTERM, stop, desktop.display)) ||
        !(children = wl_event_loop_add_signal(loop, SIGCHLD, reap, &desktop)) ||
        setenv("WAYLAND_DISPLAY", socket, 1) || setenv("XCURSOR_THEME", "Vimix-cursors", 0) ||
        setenv("XCURSOR_SIZE", "24", 0) ||
        !launch(&desktop, &desktop.terminal_child, "/usr/bin/tvvt", "--desktop-background", &restore) ||
        (panel && !launch(&desktop, &desktop.panel_child, panel, NULL, &restore)))
        goto done;
    desktop.status = 0;
    printf("Tunix nested desktop ready on %s\n", socket);
    fflush(stdout);
    wl_display_run(desktop.display);
done:
    // Tunix signal sources own waiters. Retire them before their event loop.
    if (children)
        wl_event_source_remove(children);
    if (terminate)
        wl_event_source_remove(terminate);
    if (interrupt)
        wl_event_source_remove(interrupt);
    wl_display_destroy_clients(desktop.display);
    if (desktop.toplevel.notify) {
        wl_list_remove(&desktop.toplevel.link);
        wl_list_remove(&desktop.popup.link);
        wl_list_remove(&desktop.layer.link);
    }
    stop_input(&desktop);
    if (backend)
        wlr_backend_destroy(backend);
    if (desktop.cursor)
        wlr_cursor_destroy(desktop.cursor);
    if (desktop.theme)
        wlr_xcursor_manager_destroy(desktop.theme);
    if (desktop.scene)
        wlr_scene_node_destroy(&desktop.scene->tree.node);
    if (allocator)
        wlr_allocator_destroy(allocator);
    wl_display_destroy(desktop.display);
    if (renderer)
        wlr_renderer_destroy(renderer);
    if (desktop.status)
        fputs("tunix-desktop: session failed\n", stderr);
    return desktop.status;
}
