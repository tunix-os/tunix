// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_presentation_time.h>
#include "tvvt-shell-v1-server.h"

static bool private_runtime(void) {
    const char* runtime = getenv("XDG_RUNTIME_DIR");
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

static bool attach_native(void* opaque, struct NativeDesktop* head) {
    struct Desktop* desktop = opaque;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!connector(output) && !output->retired && output->native == head)
            return add_output(desktop, native_output(head), head, 0, 0, 0, output);
    }
    return add_output(desktop, native_output(head), head, 0, 0, 0, NULL);
}

static int usage(FILE* stream) {
    fputs(
        "usage: tvvt-wc [--local-session [--gpu]] [--no-terminal] [--no-xwayland] [--socket NAME]\n"
        "               [--panel /path/to/program]\n"
        "       tvvt-wc --defaults | --check-config FILE | --help\n",
        stream);
    return stream == stdout ? 0 : 2;
}

int main(int argc, char** argv) {
    const char *socket = NULL, *panel = NULL;
    bool direct = false, accelerated = false, no_terminal = false, no_xwayland = false;
    if (argc == 3 && !strcmp(argv[1], "--check-config"))
        return check_shortcuts(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "--defaults"))
        return list_shortcuts();
    if (argc == 2 && !strcmp(argv[1], "--help"))
        return usage(stdout);
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--socket") && i + 1 < argc)
            socket = argv[++i];
        else if (!strcmp(argv[i], "--panel") && i + 1 < argc && argv[i + 1][0] == '/')
            panel = argv[++i];
        else if (!strcmp(argv[i], "--local-session"))
            direct = true;
        else if (!strcmp(argv[i], "--no-terminal"))
            no_terminal = true;
        else if (!strcmp(argv[i], "--no-xwayland"))
            no_xwayland = true;
        else if (!strcmp(argv[i], "--gpu"))
            accelerated = true;
        else
            return usage(stderr);
    }
    if (accelerated && !direct)
        return usage(stderr);
    if (!private_runtime()) {
        fputs("tvvt-wc: private XDG_RUNTIME_DIR required\n", stderr);
        return 1;
    }
    setlocale(LC_CTYPE, "");
    wlr_log_init(getenv("TUNIX_DESKTOP_DEBUG") ? WLR_DEBUG : WLR_ERROR, NULL);
    struct Desktop desktop = {.panel_child.pid = -1, .terminal_disabled = no_terminal, .status = 1};
    desktop.trace_launcher = getenv("TUNIX_LAUNCHER_TRACE") != NULL;
    const char* order = getenv("TVVT_MONITOR_LAYOUT");
    if (order && (desktop.order = monitor_order(order)) == BAD_ORDER) {
        wlr_log(WLR_ERROR, "Unknown TVVT_MONITOR_LAYOUT, using row");
        desktop.order = ROW;
    }

    // The Wayland timers and renderer can start threads. All must inherit
    // the blocked signals so the event-loop waiters are their sole consumers.
    const struct sigaction child = {.sa_handler = SIG_DFL};
    sigset_t blocked;
    sigemptyset(&blocked);
    // At shutdown the session leader can exit before we dispatch TERM.
    // Treat the resulting terminal hangup as a normal logout too, so the
    // compositor can withdraw its X listeners and unlink the login cookie.
    sigaddset(&blocked, SIGHUP);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGCHLD);
    // An X selection recipient may discard its pipe midway through a paste.
    // Let the bridge observe EPIPE. Spawned clients restore the original mask.
    sigaddset(&blocked, SIGPIPE);
    if (sigaction(SIGCHLD, &child, NULL) || sigprocmask(SIG_BLOCK, &blocked, &desktop.child_mask))
        return 1;
    wl_list_init(&desktop.appearance_bindings);
    wl_list_init(&desktop.outputs);
    wl_list_init(&desktop.shells);
    wl_list_init(&desktop.views);
    wl_list_init(&desktop.actions);
    wl_list_init(&desktop.pointers);
    desktop.display = wl_display_create();
    if (!desktop.display)
        return 1;
    struct wl_event_loop* loop = wl_display_get_event_loop(desktop.display);
    struct wl_event_source *hangup = NULL, *interrupt = NULL, *terminate = NULL, *children = NULL;
    bool key_trace_ready = true;
    const char* limit = direct ? getenv("TUNIX_KEY_TRACE") : NULL;
    if (limit) {
        char* end;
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
        native_trace_input(desktop.native, true, desktop.key_flush ? flush_key_batch : NULL,
                           &desktop);
    }
    struct wlr_backend* backend = desktop.native ? native_backend(desktop.native)
                                  : direct       ? NULL
                                                 : wlr_wl_backend_create(loop, NULL);
    struct wlr_renderer* renderer =
        desktop.native ? native_renderer(desktop.native) : wlr_pixman_renderer_create();
    struct wlr_allocator* allocator = desktop.native ? native_allocator(desktop.native)
                                      : backend && renderer
                                          ? wlr_allocator_autocreate(backend, renderer)
                                          : NULL;
    struct wlr_compositor* compositor;
    if (!key_trace_ready || !tracing || !allocator || !renderer ||
        !wlr_renderer_init_wl_shm(renderer, desktop.display) ||
        !(compositor = wlr_compositor_create(desktop.display, 6, renderer)) ||
        !wlr_subcompositor_create(desktop.display) ||
        !wlr_data_device_manager_create(desktop.display))
        goto done;

    desktop.scene = wlr_scene_create();
    struct wlr_scene_tree* root = desktop.scene ? &desktop.scene->tree : NULL;
    if (!root)
        goto done;
    desktop.backend = backend;
    desktop.allocator = allocator;
    desktop.renderer = renderer;
    desktop.xdg = wlr_xdg_shell_create(desktop.display, 6);
    desktop.layer_shell = wlr_layer_shell_v1_create(desktop.display, 4);
    desktop.decorations = wlr_xdg_decoration_manager_v1_create(desktop.display);
    desktop.tasks = wlr_foreign_toplevel_manager_v1_create(desktop.display);
    desktop.appearance = appearance_get_themes();
    if (*desktop.appearance.cursor_theme)
        setenv("XCURSOR_THEME", desktop.appearance.cursor_theme, 1);
    desktop.legacy_frames = wlr_server_decoration_manager_create(desktop.display);
    load_decoration_theme(&desktop);
    desktop.layout = wlr_output_layout_create(desktop.display);
    if (!desktop.legacy_frames || !desktop.xdg || !desktop.layer_shell || !desktop.tasks ||
        !desktop.decorations || !desktop.layout ||
        !wlr_xdg_wm_dialog_v1_create(desktop.display, 1) ||
        !wlr_fractional_scale_manager_v1_create(desktop.display, 1) ||
        !wlr_viewporter_create(desktop.display) ||
        !wlr_presentation_create(desktop.display, backend, 1) ||
        !wlr_xdg_output_manager_v1_create(desktop.display, desktop.layout) ||
        !start_input(&desktop, backend, desktop.layout) || !start_workspaces(&desktop) ||
        !register_actions(&desktop) || !start_idle(&desktop) || !start_capture(&desktop) ||
        !start_monitors(&desktop))
        goto done;
    subscribe(&desktop.layout->events.change, &desktop.layout_changed, layout_changed);
    wl_display_set_global_filter(desktop.display, visible_global, &desktop);
    wlr_server_decoration_manager_set_default_mode(desktop.legacy_frames,
                                                   WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
    subscribe(&desktop.legacy_frames->events.new_decoration, &desktop.new_legacy_frame,
              new_legacy_frame);
    subscribe(&desktop.decorations->events.new_toplevel_decoration, &desktop.new_decoration,
              new_decoration);
    subscribe(&desktop.xdg->events.new_toplevel, &desktop.toplevel, new_view);
    subscribe(&desktop.xdg->events.new_popup, &desktop.popup, new_popup);
    watch_popup_grabs(&desktop);
    subscribe(&desktop.layer_shell->events.new_surface, &desktop.layer, new_panel);
    subscribe(&desktop.input.seat->events.request_set_selection, &desktop.input.selection,
              request_selection);
    if (!wlr_backend_start(backend))
        goto done;
    if (direct) {
        native_on_output(desktop.native, attach_native, &desktop);
        native_on_inventory(desktop.native, inventory_changed);
        for (struct NativeDesktop* head = desktop.native; head; head = native_next(head)) {
            if (!attach_native(&desktop, head))
                goto done;
        }
    } else if (attach_virtual(&desktop, NULL, 960, 600, 0))
        goto done;
    if (direct && !native_publish(desktop.native))
        goto done;

    if (socket) {
        if (wl_display_add_socket(desktop.display, socket))
            goto done;
    } else if (!(socket = wl_display_add_socket_auto(desktop.display))) {
        goto done;
    }
    desktop.shell_api =
        wl_global_create(desktop.display, &tvvt_shell_v1_interface, 5, &desktop, bind_shell);
    if (!desktop.shell_api || !register_settings(&desktop) ||
        !wl_global_create(desktop.display, &tunix_appearance_v1_interface, 2, &desktop,
                          bind_appearance))
        goto done;
    if (!(hangup = wl_event_loop_add_signal(loop, SIGHUP, stop, desktop.display)) ||
        !(interrupt = wl_event_loop_add_signal(loop, SIGINT, stop, desktop.display)) ||
        !(terminate = wl_event_loop_add_signal(loop, SIGTERM, stop, desktop.display)) ||
        !(children = wl_event_loop_add_signal(loop, SIGCHLD, reap, &desktop)) ||
        setenv("WAYLAND_DISPLAY", socket, 1) || setenv("XDG_CURRENT_DESKTOP", "TVVT", 1) ||
        // A hint for toolkit selection, never authority to submit GPU work.
        setenv("TVVT_RENDERER", wlr_renderer_is_pixman(renderer) ? "pixman" : "egl", 1) ||
        setenv("XDG_SESSION_TYPE", "wayland", 1) || setenv("XCURSOR_THEME", "Vimix-cursors", 0) ||
        setenv("XCURSOR_SIZE", "24", 0) || unsetenv("WAYLAND_SOCKET"))
        goto done;
    // A nested session must never inherit its parent desktop's X clients.
    if (unsetenv("DISPLAY") || unsetenv("XAUTHORITY"))
        goto done;
    if (!no_xwayland && !start_xwayland(&desktop, compositor))
        wlr_log(WLR_ERROR, "X11 unavailable, continuing the Wayland session");
    desktop.running = true;
    start_microphone(&desktop);
    struct Output* output;
    wl_list_for_each(output, &desktop.outputs, link) refresh_terminal(output);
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
    desktop.running = false;
    wlr_log(WLR_DEBUG, "Desktop retiring signal and process watchers");
    // Tunix signal sources own waiters. Retire them before their event loop.
    if (children)
        wl_event_source_remove(children);
    if (terminate)
        wl_event_source_remove(terminate);
    if (interrupt)
        wl_event_source_remove(interrupt);
    if (hangup)
        wl_event_source_remove(hangup);
    if (desktop.panel_retry)
        wl_event_source_remove(desktop.panel_retry);
    close_launcher(&desktop);
    stop_panel(&desktop);
    stop_monitors(&desktop);
    if (desktop.appearance_reload)
        wl_event_source_remove(desktop.appearance_reload);
    wlr_log(WLR_DEBUG, "Desktop disconnecting clients");
    close_overview(&desktop);
    cancel_prompt(&desktop);
    stop_media(&desktop);
    stop_microphone(&desktop);
    stop_capture(&desktop);
    stop_xwayland(&desktop);
    wl_display_destroy_clients(desktop.display);
    stop_idle(&desktop);
    free_shortcuts(&desktop);
    wl_display_set_global_filter(desktop.display, NULL, NULL);
    if (desktop.toplevel.notify) {
        wl_list_remove(&desktop.toplevel.link);
        wl_list_remove(&desktop.popup.link);
        wl_list_remove(&desktop.keyboard_grab_begin.link);
        wl_list_remove(&desktop.keyboard_grab_end.link);
        wl_list_remove(&desktop.layer.link);
        wl_list_remove(&desktop.new_legacy_frame.link);
        wl_list_remove(&desktop.new_decoration.link);
        wl_list_remove(&desktop.input.selection.link);
    }
    if (desktop.layout_changed.notify)
        wl_list_remove(&desktop.layout_changed.link);
    stop_workspaces(&desktop);
    stop_input(&desktop);
    wlr_log(WLR_DEBUG, "Desktop retiring output backend");
    if (desktop.native && native_failed(desktop.native))
        desktop.status = 1;
    if (backend)
        wlr_backend_destroy(backend);
    if (desktop.input.cursor)
        wlr_cursor_destroy(desktop.input.cursor);
    // This also retires xdg-output before the display's final listener pass.
    wlr_output_layout_destroy(desktop.layout);
    finish_outputs(&desktop);
    if (desktop.input.theme)
        wlr_xcursor_manager_destroy(desktop.input.theme);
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
        const struct KeyForward* key = &desktop.key_forwards[i];
        fprintf(stdout, "W9KEY %zu %u %llu %llu %llu %llu %llu %llu %llu %llu %llu\n", i + 1,
                key->code, (unsigned long long)key->ns, (unsigned long long)key->received,
                (unsigned long long)key->flushing, (unsigned long long)key->frame_start,
                (unsigned long long)key->frame_end, (unsigned long long)key->frame_cpu,
                (unsigned long long)key->timing.present, (unsigned long long)key->timing.exported,
                (unsigned long long)key->timing.retired);
    }
    free(desktop.key_forwards);
    report_launcher(&desktop);
    finish_probe(&desktop.probe);
    if (desktop.status)
        fputs("tvvt-wc: session failed\n", stderr);
    return desktop.status;
}
