// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

#define SPACE_CAP(feature) EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_##feature

// A workspace is owned by its output. Its id and task relationships survive
// renumbering and migration. A handle is retired before its owner is freed.
struct Workspace* new_workspace(struct Output* output) {
    struct Desktop* desktop = output->desktop;
    if (desktop->last_space == UINT64_MAX)
        return NULL;
    struct Workspace* space = calloc(1, sizeof(*space));
    if (!space)
        return NULL;
    space->output = output;
    space->id = ++desktop->last_space;
    wl_list_init(&space->recent);
    wl_list_init(&space->branches);
    wl_list_insert(output->spaces.prev, &space->link);
    space->windows = wlr_scene_tree_create(output->stack);
    space->fullscreen = wlr_scene_tree_create(output->stack);
    const float black[4] = {0, 0, 0, 1};
    if (space->fullscreen)
        space->blank = wlr_scene_rect_create(space->fullscreen, 1, 1, black);
    char id[48];
    snprintf(id, sizeof(id), "tvvt-%llu", (unsigned long long)space->id);
    space->handle = wlr_ext_workspace_handle_v1_create(
        desktop->spaces, id, SPACE_CAP(ACTIVATE) | SPACE_CAP(REMOVE) | SPACE_CAP(ASSIGN));
    if (!space->windows || !space->blank || !space->handle) {
        destroy_workspace(space);
        return NULL;
    }
    space->handle->data = space;
    wlr_scene_node_set_enabled(&space->windows->node, false);
    wlr_scene_node_set_enabled(&space->fullscreen->node, false);
    return space;
}

void destroy_workspace(struct Workspace* space) {
    if (space->windows)
        wlr_scene_node_destroy(&space->windows->node);
    if (space->fullscreen)
        wlr_scene_node_destroy(&space->fullscreen->node);
    wlr_ext_workspace_handle_v1_destroy(space->handle);
    wl_list_remove(&space->link);
    free(space->name);
    free(space);
}

static bool vacant(const struct Workspace* space) {
    return !space->residents && !space->pinned && !space->name;
}

static void reconcile(void* data) {
    struct Desktop* desktop = data;
    desktop->reconcile = NULL;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!output->active)
            continue;
        struct Workspace* tail = wl_container_of(output->spaces.prev, tail, link);
        if (!vacant(tail) || tail->remove)
            new_workspace(output);
        // Never collect a referenced object during a grab, a commit list, or
        // the transition from one workspace to another.
        uint32_t ordinal = 0;
        struct Workspace *space, *next;
        wl_list_for_each_safe(space, next, &output->spaces, link) {
            if (vacant(space) && space != output->active && space->link.next != &output->spaces &&
                !desktop->input.grab && !desktop->input.seat->drag &&
                !desktop->input.cycle_modifiers && !desktop->overview) {
                destroy_workspace(space);
                continue;
            }
            struct wlr_ext_workspace_handle_v1* handle = space->handle;
            wlr_ext_workspace_handle_v1_set_group(handle, output->group);
            wlr_ext_workspace_handle_v1_set_active(handle, space == output->active && output->wlr);
            wlr_ext_workspace_handle_v1_set_hidden(handle, !output->wlr);
            wlr_ext_workspace_handle_v1_set_coordinates(handle, &ordinal, 1);
            char name[32];
            snprintf(name, sizeof(name), "%llu", (unsigned long long)ordinal + 1);
            wlr_ext_workspace_handle_v1_set_name(handle, space->name ? space->name : name);
            ++ordinal;
        }
    }
    refresh_overview(desktop);
}

void schedule_spaces(struct Desktop* desktop) {
    if (!desktop->reconcile && desktop->spaces)
        desktop->reconcile =
            wl_event_loop_add_idle(wl_display_get_event_loop(desktop->display), reconcile, desktop);
}

void track_workspace(struct View* view) {
    wl_list_init(&view->recent);
    if (view->space) {
        ++view->space->residents;
        schedule_spaces(view->desktop);
    }
}

void forget_workspace(struct View* view) {
    untile(view);
    wl_list_remove(&view->recent);
    if (view->space) {
        --view->space->residents;
        schedule_spaces(view->desktop);
    }
}

static void hide_workspace(struct Workspace* space) {
    wlr_scene_node_set_enabled(&space->windows->node, false);
    wlr_scene_node_set_enabled(&space->fullscreen->node, false);
}

void show_workspace(struct Workspace* space) {
    struct Output* output = space->output;
    if (output->active == space || !output->wlr)
        return;
    struct Desktop* desktop = output->desktop;
    end_grab(desktop);
    if (output->active)
        hide_workspace(output->active);
    output->active = space;
    if (output->terminal_above) {
        output->terminal_above = false;
        wlr_scene_node_place_below(&output->background->node, &output->stack->node);
    }
    wlr_scene_node_set_enabled(&space->windows->node, true);
    arrange(output);
    workspace_feedback(output);
    schedule_spaces(desktop);
}

void restore_focus(struct Output* output, struct View* except) {
    struct Desktop* desktop = output->desktop;
    struct View* view = output->active->full;
    if (view && view != except && view->surface->mapped) {
        focus_view(desktop, view_accepts_focus(view) ? view : NULL);
        return;
    }
    wl_list_for_each(view, &output->active->recent, recent) {
        if (view != except && !view->minimized && view->surface->mapped &&
            view_accepts_focus(view)) {
            focus_view(desktop, view);
            return;
        }
    }
    view = output->terminal;
    focus_view(desktop, view && view != except && terminal_enabled(desktop) && view->surface->mapped
                            ? view
                            : NULL);
}

void select_workspace(struct Workspace* space) {
    if (!space || !space->output->wlr)
        return;
    struct Output* output = space->output;
    output->desktop->current = output;
    show_workspace(space);
    restore_focus(output, NULL);
}

static void change_task_output(struct View* view, struct Output* from, struct Output* to) {
    if (!view->task || from == to)
        return;
    if (from->wlr)
        wlr_foreign_toplevel_handle_v1_output_leave(view->task, from->wlr);
    if (to->wlr)
        wlr_foreign_toplevel_handle_v1_output_enter(view->task, to->wlr);
}

void move_to_space(struct View* view, struct Workspace* target, bool follow) {
    if (!view || !view->space || !target || view->space == target || !target->output->wlr)
        return;
    struct Desktop* desktop = view->desktop;
    struct Workspace* old = view->space;
    if (desktop->input.grab == view)
        end_grab(desktop);
    bool full = is_fullscreen(view);
    if (full)
        set_fullscreen(view, false);
    change_task_output(view, old->output, target->output);
    forget_workspace(view);
    view->space = target;
    track_workspace(view);
    if (view->surface->mapped)
        wl_list_insert(&target->recent, &view->recent);
    wlr_scene_node_reparent(&view->tree->node, target->windows);
    reflow(old);
    reflow(target);
    if (full)
        set_fullscreen(view, true);
    else
        layout_view(view, true);
    if (follow)
        focus_view(desktop, view);
    else if (desktop->input.focus == view)
        restore_focus(old->output, NULL);
}

static void reassign(struct Workspace* space, struct Output* to) {
    struct Output* from = space->output;
    wl_list_remove(&space->link);
    wl_list_insert(to->spaces.prev, &space->link);
    space->output = to;
    hide_workspace(space);
    wlr_scene_node_reparent(&space->windows->node, to->stack);
    wlr_scene_node_reparent(&space->fullscreen->node, to->stack);
    struct View* view;
    wl_list_for_each(view, &space->recent, recent) change_task_output(view, from, to);
    schedule_spaces(to->desktop);
}

void migrate_spaces(struct Output* from, struct Output* to) {
    struct Desktop* desktop = from->desktop;
    // Focus is deliberately clear during last-output loss. Preserve that
    // output's selected workspace if a different connector returns first.
    bool follow = desktop->input.focus ? desktop->input.focus->space == from->active
                                       : desktop->current == from;
    struct Workspace *space, *next;
    wl_list_for_each_safe(space, next, &from->spaces, link) reassign(space, to);
    if (follow)
        show_workspace(from->active);
    from->active = NULL;
    if (desktop->current == from)
        desktop->current = to;
    arrange(to);
    if (!desktop->input.focus || desktop->input.focus == from->terminal)
        restore_focus(to, NULL);
}

static struct Workspace* neighbor(struct Workspace* space, bool previous) {
    struct wl_list* link = previous ? space->link.prev : space->link.next;
    if (link == &space->output->spaces)
        return NULL;
    return wl_container_of(link, space, link);
}

static bool vacate(struct Workspace* space) {
    if (space != space->output->active)
        return true;
    struct Workspace* other = neighbor(space, false);
    if (!other)
        other = neighbor(space, true);
    if (!other)
        other = new_workspace(space->output);
    if (!other)
        return false;
    select_workspace(other);
    return true;
}

static void workspace_commit(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, workspace_commit);
    struct wlr_ext_workspace_v1_commit_event* event = data;
    struct wlr_ext_workspace_v1_request* request;
    wl_list_for_each(request, event->requests, link) {
        switch (request->type) {
        case WLR_EXT_WORKSPACE_V1_REQUEST_CREATE_WORKSPACE: {
            if (!request->create_workspace.group)
                break;
            struct Output* output = request->create_workspace.group->data;
            struct Workspace* space = new_workspace(output);
            if (space) {
                space->pinned = true;
                if (request->create_workspace.name[0])
                    space->name = strdup(request->create_workspace.name);
            }
            break;
        }
        case WLR_EXT_WORKSPACE_V1_REQUEST_ACTIVATE:
            if (request->activate.workspace)
                select_workspace(request->activate.workspace->data);
            break;
        case WLR_EXT_WORKSPACE_V1_REQUEST_ASSIGN: {
            if (!request->assign.workspace || !request->assign.group)
                break;
            struct Workspace* space = request->assign.workspace->data;
            struct Output* output = request->assign.group->data;
            if (space->output != output && space->output->wlr && vacate(space)) {
                reassign(space, output);
                select_workspace(space);
            }
            break;
        }
        case WLR_EXT_WORKSPACE_V1_REQUEST_REMOVE: {
            if (!request->remove.workspace)
                break;
            struct Workspace* space = request->remove.workspace->data;
            if (!space->residents && space->output->wlr && vacate(space)) {
                space->remove = true;
                space->pinned = false;
                free(space->name);
                space->name = NULL;
            }
            break;
        }
        case WLR_EXT_WORKSPACE_V1_REQUEST_DEACTIVATE:
            break; // Exactly one active workspace per live monitor.
        }
    }
    schedule_spaces(desktop);
}

struct View* view_for_surface(struct wlr_surface* surface) {
    if (!surface)
        return NULL;
    struct wlr_surface* root = wlr_surface_get_root_surface(surface);
    struct wlr_xdg_popup* popup;
    while (root && (popup = wlr_xdg_popup_try_from_wlr_surface(root)))
        root = popup->parent;
    struct wlr_xwayland_surface* x11 =
        root ? wlr_xwayland_surface_try_from_wlr_surface(root) : NULL;
    if (x11)
        return x11->data;
    struct wlr_xdg_surface* xdg = root ? wlr_xdg_surface_try_from_wlr_surface(root) : NULL;
    struct wlr_scene_tree* tree = xdg ? xdg->data : NULL;
    return tree ? tree->node.data : NULL;
}

static void activate(struct wl_listener* listener, void* data) {
    struct Desktop* desktop = wl_container_of(listener, desktop, activate);
    const struct wlr_xdg_activation_v1_request_activate_event* request = data;
    struct wlr_xdg_activation_token_v1* token = request->token;
    struct wlr_seat* seat = desktop->input.seat;
    // wlroots validates the serial against the issuing client and consumes
    // the token once. Reject anonymous issuers and stale foreground focus.
    if (!token->surface || !token->serial || token->seat != seat ||
        (token->surface != seat->keyboard_state.focused_surface &&
         token->surface != seat->pointer_state.focused_surface))
        return;
    struct View* view = view_for_surface(request->surface);
    if (!view || view->background || !view->surface->mapped)
        return;
    if (view->space->full && !is_fullscreen(view))
        set_fullscreen(view->space->full, false);
    set_minimized(view, false);
    focus_view(desktop, view);
}

bool start_workspaces(struct Desktop* desktop) {
    desktop->spaces = wlr_ext_workspace_manager_v1_create(desktop->display, 1);
    desktop->activation = wlr_xdg_activation_v1_create(desktop->display);
    if (!desktop->spaces || !desktop->activation)
        return false;
    subscribe(&desktop->spaces->events.commit, &desktop->workspace_commit, workspace_commit);
    subscribe(&desktop->activation->events.request_activate, &desktop->activate, activate);
    return true;
}

void stop_workspaces(struct Desktop* desktop) {
    if (desktop->reconcile)
        wl_event_source_remove(desktop->reconcile);
    if (desktop->workspace_commit.notify)
        wl_list_remove(&desktop->workspace_commit.link);
    if (desktop->activate.notify)
        wl_list_remove(&desktop->activate.link);
}

// Commit the chosen window to focus history only once per traversal.
void finish_cycle(struct Desktop* desktop) {
    if (!desktop->input.cycle_modifiers)
        return;
    desktop->input.cycle_modifiers = 0;
    struct View* view = desktop->input.focus;
    if (view && !view->background) {
        wl_list_remove(&view->recent);
        wl_list_insert(&view->space->recent, &view->recent);
    }
    schedule_spaces(desktop);
}

static int cycle(struct Desktop* desktop, bool reverse) {
    struct Workspace* space = desktop->current->active;
    if (wl_list_empty(&space->recent))
        return ENOENT;
    struct View* current = desktop->input.focus;
    struct wl_list* at = current && current->space == space ? &current->recent : &space->recent;
    struct wl_list* start = at;
    struct View* next = NULL;
    do {
        at = reverse ? at->prev : at->next;
        if (at == &space->recent)
            continue;
        next = wl_container_of(at, next, recent);
        if (view_accepts_focus(next))
            break;
        next = NULL;
    } while (at != start);
    if (!next)
        return ENOENT;
    struct wlr_keyboard* keyboard = wlr_seat_get_keyboard(desktop->input.seat);
    // A custom binding can use any modifier. Shift commonly changes direction
    // mid-cycle, so include it only when it is the sole modifier.
    const uint32_t mods = keyboard ? wlr_keyboard_get_modifiers(keyboard) : 0;
    const uint32_t held = mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO);
    desktop->input.cycle_modifiers = held ? held : (mods & WLR_MODIFIER_SHIFT);
    if (space->full && next != space->full)
        set_fullscreen(space->full, false);
    set_minimized(next, false);
    focus_view(desktop, next);
    return 0;
}

static struct Workspace* resolve_space(struct Output* output, const char* argument) {
    if (!strcmp(argument, "previous"))
        return neighbor(output->active, true);
    if (!strcmp(argument, "next"))
        return neighbor(output->active, false);
    if (!*argument || strspn(argument, "0123456789") != strlen(argument))
        return NULL;
    unsigned long index = strtoul(argument, NULL, 10);
    if (!index)
        return NULL;
    struct Workspace* space;
    wl_list_for_each(space, &output->spaces, link) if (!--index) return space;
    return NULL;
}

static int move_monitor(struct Desktop* desktop, struct View* view, const char* direction) {
    const enum wlr_direction toward = !strcmp(direction, "left")    ? WLR_DIRECTION_LEFT
                                      : !strcmp(direction, "right") ? WLR_DIRECTION_RIGHT
                                      : !strcmp(direction, "up")    ? WLR_DIRECTION_UP
                                      : !strcmp(direction, "down")  ? WLR_DIRECTION_DOWN
                                                                    : 0;
    if (!toward)
        return EINVAL;
    struct Output* output = view_output(view);
    struct wlr_output* next = wlr_output_layout_adjacent_output(
        desktop->layout, toward, output->wlr, output->root->node.x + view->box.x,
        output->root->node.y + view->box.y);
    if (!next)
        return ENOENT;
    struct Output* target = next->data;
    move_to_space(view, target->active, true);
    return 0;
}

int workspace_action(struct Desktop* desktop, const char* action, const char* argument) {
    struct Output* output = desktop->current;
    if (!output || !output->wlr)
        return ENODEV;
    struct View* view = desktop->input.focus;
    if (!strcmp(action, "cycle") || !strcmp(action, "cycle-reverse"))
        return cycle(desktop, !strcmp(action, "cycle-reverse"));
    if (!strcmp(action, "pin-workspace")) {
        output->active->pinned = !output->active->pinned;
        schedule_spaces(desktop);
        return 0;
    }
    if (!strcmp(action, "rename-workspace")) {
        char* copy = *argument ? strdup(argument) : NULL;
        if (*argument && !copy)
            return ENOMEM;
        free(output->active->name);
        output->active->name = copy;
        schedule_spaces(desktop);
        return 0;
    }
    if (!strcmp(action, "move-monitor"))
        return view && !view->background ? move_monitor(desktop, view, argument) : ENOENT;
    if (strcmp(action, "workspace") && strcmp(action, "move-workspace"))
        return ENOTSUP;
    struct Workspace* target = resolve_space(output, argument);
    if (!target)
        return ENOENT;
    if (!strcmp(action, "workspace"))
        select_workspace(target);
    else if (view && !view->background)
        move_to_space(view, target, false);
    else
        return ENOENT;
    return 0;
}
