// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// Only the transient label moves when a workspace changes. A busy
// application keeps its geometry, frame clock and input coordinates.
struct Transition {
    struct Output* output;
    struct wlr_scene_tree* tree;
    struct wl_event_source* timeout;
    uint64_t start;
    int x;
    bool leaving;
};

void stop_transition(struct Output* output) {
    struct Transition* t = output->transition;
    if (!t)
        return;
    output->transition = NULL;
    if (t->timeout)
        wl_event_source_remove(t->timeout);
    if (t->tree)
        wlr_scene_node_destroy(&t->tree->node);
    free(t);
}

static int dismiss(void* data) {
    struct Transition* t = data;
    t->leaving = true;
    t->start = probe_clock();
    wlr_output_schedule_frame(t->output->wlr);
    return 0;
}

void workspace_feedback(struct Output* output) {
    struct Desktop* desktop = output->desktop;
    stop_transition(output);
    if (!desktop->running || !output->wlr || desktop->appearance.reduced_motion ||
        desktop->overview || desktop->prompt || desktop->idle.parked || desktop->idle.locking ||
        output->active->full)
        return;
    int width = output->bounds.width / 3;
    if (width > 260)
        width = 260;
    if (width < 100 || output->bounds.height < 110)
        return;
    struct Transition* t = calloc(1, sizeof(*t));
    if (!t)
        return;
    output->transition = t;
    t->output = output;
    t->tree = wlr_scene_tree_create(&desktop->scene->tree);
    t->timeout = wl_event_loop_add_timer(wl_display_get_event_loop(desktop->display), dismiss, t);
    const float base[] = {.047f, .071f, .106f, 1};
    if (!t->timeout || !t->tree || !wlr_scene_rect_create(t->tree, width, 38, base) ||
        !wlr_scene_rect_create(t->tree, width, 2, desktop->decor_theme.accent))
        goto fail;
    size_t ordinal = 1;
    struct Workspace* space;
    wl_list_for_each(space, &output->spaces, link) {
        if (space == output->active)
            break;
        ordinal++;
    }
    struct wlr_scene_buffer* title = wlr_scene_buffer_create(t->tree, NULL);
    char* text = NULL;
    const char* name = output->active->name;
    if (!title || asprintf(&text, "Workspace %zu%s%s", ordinal, name ? "  " : "", name ?: "") < 0 ||
        !label_buffer(desktop, title, text, 0xe9f5ff, width - 28, 36, CLIP_LABEL)) {
        free(text);
        goto fail;
    }
    free(text);
    wlr_scene_node_set_position(&title->node, 14, 2);
    t->x = output->root->node.x + (output->bounds.width - width) / 2;
    t->start = probe_clock();
    wlr_scene_node_set_position(&t->tree->node, t->x, output->root->node.y);
    if (!wl_event_source_timer_update(t->timeout, 680))
        return;
fail:
    stop_transition(output);
}

bool animate(struct Output* output) {
    if (!output->transition && !output->deck)
        return false;
    uint64_t now = probe_clock();
    bool redraw = animate_cards(output, now);
    struct Transition* t = output->transition;
    if (t) {
        const uint64_t slide = 115000000;
        uint64_t age = now - t->start;
        if (age >= slide && t->leaving) {
            stop_transition(output);
            return redraw;
        }
        float x = age >= slide ? 1.f : (float)age / slide;
        float eased = x * (2 - x);
        int offset = 18 * (t->leaving ? 1.f - eased : eased);
        wlr_scene_node_set_position(&t->tree->node, t->x, output->root->node.y + offset);
        redraw |= age < slide;
    }
    return redraw;
}
