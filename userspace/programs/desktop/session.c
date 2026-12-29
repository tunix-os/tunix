// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

static void child_disconnect(struct wl_listener* listener, void* data) {
    (void)data;
    struct Child* child = wl_container_of(listener, child, destroy);
    wl_list_remove(&child->destroy.link);
    child->connection = NULL;
}

bool launch(struct Desktop* desktop, struct Child* child, const char* path, const char* argument,
            const sigset_t* restore) {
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
        if (child == &desktop->panel_child &&
            (desktop->panel_recovery ? setenv("TVVT_PANEL_RECOVERY", "1", 1)
                                     : unsetenv("TVVT_PANEL_RECOVERY")))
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

int restart_panel(void* data) {
    struct Desktop* desktop = data;
    desktop->panel_mapped = false;
    probe_panel_start(desktop);
    if (launch(desktop, &desktop->panel_child, desktop->panel_path, NULL, &desktop->child_mask))
        wlr_log(WLR_DEBUG, "Desktop panel launched pid=%d", desktop->panel_child.pid);
    else
        wl_event_source_timer_update(desktop->panel_retry, 1000);
    return 0;
}

void stop_panel(struct Desktop* desktop) {
    probe_panel_stop(desktop);
    const pid_t pid = desktop->panel_child.pid;
    if (pid <= 0)
        return;
    // A panel may still have timers, workers and an IPC listener even when
    // it has no mapped window. A Wayland disconnect alone cannot retire it.
    // Only our event loop reaps this child, so its PID cannot be recycled
    // between waitpid and kill. Never signal the session's process group.
    desktop->panel_child.pid = -1;
    const pid_t ready = waitpid(pid, NULL, WNOHANG);
    if (ready == pid || (ready < 0 && errno == ECHILD))
        return;

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    kill(pid, SIGTERM);
    struct timespec start, now;
    // Give a user-installed panel a short grace period without letting
    // unrelated child exits prolong logout. SIGCHLD is blocked at startup.
    if (!clock_gettime(CLOCK_MONOTONIC, &start)) {
        while (!clock_gettime(CLOCK_MONOTONIC, &now)) {
            const pid_t result = waitpid(pid, NULL, WNOHANG);
            if (result == pid || (result < 0 && errno == ECHILD))
                return;
            const int64_t elapsed =
                (now.tv_sec - start.tv_sec) * 1000000000LL + now.tv_nsec - start.tv_nsec;
            if (elapsed >= 250000000)
                break;
            const struct timespec timeout = {.tv_nsec = 250000000 - elapsed};
            if (sigtimedwait(&mask, NULL, &timeout) < 0 && errno != EINTR)
                break;
        }
    }
    if (waitpid(pid, NULL, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        }
    }
}

int stop(int signal, void* data) {
    (void)signal;
    wl_display_terminate(data);
    return 0;
}

int reap(int signal, void* data) {
    (void)signal;
    struct Desktop* desktop = data;
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        if (pid == desktop->panel_child.pid) {
            probe_panel_stop(desktop);
            // One provider-independent hint for the next launch. A runtime
            // crash after mapping does not downgrade a healthy GPU path.
            desktop->panel_recovery = !desktop->panel_mapped && status != 0;
            desktop->panel_child.pid = -1;
            if (desktop->panel_child.connection)
                wl_client_destroy(desktop->panel_child.connection);
            // Coalesce successive crashes so a broken panel cannot starve
            // the terminal and other clients.
            wl_event_source_timer_update(desktop->panel_retry, 1000);
        }
        struct Output* output;
        wl_list_for_each(output, &desktop->outputs, link) {
            struct Child* child = &output->terminal_child;
            if (pid != child->pid)
                continue;
            child->pid = -1;
            if (child->connection)
                wl_client_destroy(child->connection);
            if (output->terminal_retry && terminal_enabled(desktop) && output->wlr)
                wl_event_source_timer_update(output->terminal_retry, 1000);
            collect_output(output);
            break;
        }
    }
    return 0;
}

// Launched applications reconnect through the public socket. They never
// inherit the shell's private registry, even when a panel requested a launch.
static bool launch_public(struct Desktop* desktop, char* const argv[]) {
    pid_t pid = fork();
    if (!pid) {
        if (sigprocmask(SIG_SETMASK, &desktop->child_mask, NULL) || unsetenv("WAYLAND_SOCKET"))
            _exit(126);
        execvp(argv[0], argv);
        _exit(127);
    }
    return pid > 0;
}

bool spawn_application(struct Desktop* desktop, const char* program, const char* argument) {
    if (!program)
        return launch_public(desktop, (char*[]){"/bin/sh", "-c", (char*)argument, NULL});
    return launch_public(desktop, (char*[]){(char*)program, (char*)argument, NULL});
}

void publish_x11_environment(struct Desktop* desktop) {
    // startwayland starts its private session bus before the compositor.
    // Never overwrite the activation environment of a parent or external bus.
    const char* bus = getenv("DBUS_SESSION_BUS_ADDRESS");
    char* expected;
    if (!desktop->native || !bus ||
        asprintf(&expected, "unix:path=%s/bus", getenv("XDG_RUNTIME_DIR")) < 0)
        return;
    const bool local = !strcmp(bus, expected);
    free(expected);
    char* args[] = {"/usr/bin/dbus-update-activation-environment", "DISPLAY", "XAUTHORITY", NULL};
    if (local && !access(args[0], X_OK) && !launch_public(desktop, args))
        wlr_log_errno(WLR_ERROR, "Could not publish X11 session environment");
}

bool terminal_enabled(const struct Desktop* desktop) {
    return desktop->appearance.big_terminal && !desktop->terminal_disabled;
}

static int restart_terminal(void* data) {
    struct Output* output = data;
    struct Desktop* desktop = output->desktop;
    if (!desktop->running || !output->wlr || !terminal_enabled(desktop) ||
        output->terminal_child.pid > 0)
        return 0;
    if (!launch(desktop, &output->terminal_child, "/usr/bin/tvvtt", "--desktop-background",
                &desktop->child_mask))
        wl_event_source_timer_update(output->terminal_retry, 1000);
    else
        wlr_log(WLR_DEBUG, "Big Terminal launched pid=%d on %s", output->terminal_child.pid,
                output->wlr->name);
    return 0;
}

void refresh_terminal(struct Output* output) {
    struct Desktop* desktop = output->desktop;
    const bool enabled = terminal_enabled(desktop);
    wlr_scene_node_set_enabled(&output->background->node, enabled);
    if (!enabled) {
        if (output->terminal && output->terminal == desktop->input.focus)
            focus_view(desktop, NULL);
        return;
    }
    if (!desktop->running || !output->wlr)
        return;
    if (!output->terminal_retry)
        output->terminal_retry = wl_event_loop_add_timer(
            wl_display_get_event_loop(desktop->display), restart_terminal, output);
    if (output->terminal_retry)
        restart_terminal(output);
    if (output->terminal && output->terminal->surface->mapped && !desktop->input.focus)
        focus_view(desktop, output->terminal);
}
