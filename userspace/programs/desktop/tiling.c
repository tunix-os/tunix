// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// Splitting a leaf appends one branch. Collapsing a pair promotes the
// survivor in place. This keeps parent-before-child order, allowing two
// linear passes even for a highly unbalanced tree, with constant stack use.
struct Split {
    struct wl_list link;
    struct Cell cell, *first, *last;
    bool vertical; // a horizontal divider, stacking the two windows
    double ratio;
};

static void substitute(struct Workspace* space, struct Cell* before, struct Cell* after) {
    struct Split* parent = before->parent;
    if (!parent)
        space->root = after;
    else if (before == parent->first)
        parent->first = after;
    else
        parent->last = after;
    after->parent = parent;
}

void untile(struct View* view) {
    if (!view->space)
        return;
    struct Split* branch = view->tile.parent;
    if (branch) {
        struct Cell* other = branch->first == &view->tile ? branch->last : branch->first;
        substitute(view->space, &branch->cell, other);
        wl_list_remove(&branch->link);
        free(branch);
    } else if (view->space->root == &view->tile) {
        view->space->root = NULL;
    }
    view->tile = (struct Cell){0};
    view->tiled = false;
}

static bool attached(struct View* view) {
    return view->tile.parent || view->space->root == &view->tile;
}

static void insert(struct View* view, struct Cell* beside) {
    struct Workspace* space = view->space;
    if (!space->root) {
        space->root = &view->tile;
        return;
    }
    struct Split* branch = calloc(1, sizeof(*branch));
    if (!branch)
        return; // Keep the new client floating on allocation failure.
    branch->first = beside;
    branch->last = &view->tile;
    branch->ratio = 0.5;
    struct wlr_box box = beside->box.width ? beside->box : space->output->usable;
    branch->vertical = box.height > box.width;
    substitute(space, beside, &branch->cell);
    beside->parent = view->tile.parent = branch;
    wl_list_insert(space->branches.prev, &branch->link);
}

static void measure(struct Split* branch) {
    struct Cell *a = branch->first, *b = branch->last;
    int width = a->min_w > b->min_w ? a->min_w : b->min_w;
    int height = a->min_h > b->min_h ? a->min_h : b->min_h;
    if (branch->vertical)
        height = clamp_axis((int64_t)a->min_h + b->min_h, 0, INT_MAX);
    else
        width = clamp_axis((int64_t)a->min_w + b->min_w, 0, INT_MAX);
    branch->cell.min_w = width;
    branch->cell.min_h = height;
}

static void divide(struct Split* branch) {
    struct Cell *a = branch->first, *b = branch->last;
    struct wlr_box rect = branch->cell.box;
    a->box = b->box = rect;
    if (!a->min_w || !b->min_w)
        return; // A minimized subtree lends its entire allocation to its sibling.
    if (branch->vertical) {
        int first = clamp_axis(rect.height * branch->ratio, a->min_h, rect.height - b->min_h);
        a->box.height = first;
        b->box.y += first;
        b->box.height -= first;
    } else {
        int first = clamp_axis(rect.width * branch->ratio, a->min_w, rect.width - b->min_w);
        a->box.width = first;
        b->box.x += first;
        b->box.width -= first;
    }
}

static bool eligible(struct View* view, struct SizeHints hints) {
    return !view->floating_override && !parent_view(view) &&
           !(hints.min_w == hints.max_w && hints.min_h == hints.max_h);
}

void reflow(struct Workspace* space) {
    if (!space || !space->output->wlr)
        return;
    // Map, unmap, minimize and transfer all reflow the affected workspaces.
    // Visibility changes matter even in stacking mode with unchanged boxes.
    if (space == space->output->active && space->output->desktop->overlap_observers)
        queue_layout_report(space->output->desktop);
    if (!space->binary)
        return;
    struct Cell* beside = NULL;
    struct View* view;
    wl_list_for_each(view, &space->recent, recent) {
        if (attached(view)) {
            beside = &view->tile;
            break;
        }
    }
    // The first layout seeds the tree oldest-first. Later maps split the
    // most recently focused tiled window, preserving user-adjusted ratios.
    wl_list_for_each_reverse(view, &space->recent, recent) {
        struct SizeHints hints = size_hints(view);
        bool fit = eligible(view, hints);
        if (!attached(view) && fit && !view->minimized) {
            insert(view, beside);
            if (attached(view))
                beside = &view->tile;
        }
        bool participating = fit && attached(view) && !view->minimized && !is_fullscreen(view);
        view->tile.min_w = participating ? hints.min_w : 0;
        view->tile.min_h = participating ? hints.min_h : 0;
    }
    struct Split* branch;
    wl_list_for_each_reverse(branch, &space->branches, link) measure(branch);
    struct wlr_box area = space->output->usable;
    bool fits =
        space->root && space->root->min_w <= area.width && space->root->min_h <= area.height;
    if (fits) {
        space->root->box = area;
        wl_list_for_each(branch, &space->branches, link) divide(branch);
    }
    // When even the minimum sizes do not fit, temporarily stack. Never
    // discard the split topology or overwrite saved floating positions.
    wl_list_for_each(view, &space->recent, recent) {
        view->tiled = fits && view->tile.min_w;
        layout_view(view, true);
    }
}

void tile_changed(struct View* view) {
    if (view->space->binary)
        reflow(view->space);
    else
        layout_view(view, true);
}

static int set_layout(struct Workspace* space, const char* arg) {
    bool enabled = !strcmp(arg, "toggle") ? !space->binary : !strcmp(arg, "binary");
    if (strcmp(arg, "stacking") && strcmp(arg, "binary") && strcmp(arg, "toggle"))
        return EINVAL;
    if (space->binary != enabled) {
        end_grab(space->output->desktop);
        space->binary = enabled;
        struct View* view;
        wl_list_for_each(view, &space->recent, recent) view->tiled = false;
        arrange(space->output);
    }
    return 0;
}

int tiling_action(struct Desktop* desktop, const char* action, const char* arg) {
    if (!desktop->current || !desktop->current->wlr)
        return ENODEV;
    struct Workspace* space = desktop->current->active;
    if (!strcmp(action, "layout"))
        return set_layout(space, arg);
    struct View* view = desktop->input.focus;
    if (!view || view->space != space || !space->binary)
        return ENOENT;
    if (!strcmp(action, "floating")) {
        end_grab(desktop);
        view->floating_override = !view->floating_override;
        view->zone = (struct wlr_box){0};
        reflow(space);
        return 0;
    }
    if (!view->tiled || !view->tile.parent)
        return ENOENT;
    struct Split* branch = view->tile.parent;
    if (!strcmp(action, "split")) {
        if (!strcmp(arg, "toggle"))
            branch->vertical = !branch->vertical;
        else if (!strcmp(arg, "vertical") || !strcmp(arg, "horizontal"))
            branch->vertical = !strcmp(arg, "vertical");
        else
            return EINVAL;
    } else if (!strcmp(action, "swap")) {
        struct Cell* first = branch->first;
        branch->first = branch->last;
        branch->last = first;
    } else if (!strcmp(action, "ratio")) {
        char* end;
        long amount = strtol(arg, &end, 10);
        if (!*arg || *end || amount <= -100 || amount >= 100)
            return EINVAL;
        double ratio = amount / 100.0;
        if (*arg == '+' || *arg == '-')
            ratio += branch->ratio;
        if (ratio <= 0 || ratio >= 1)
            return ERANGE;
        branch->ratio = ratio;
    } else
        return ENOTSUP;
    reflow(space);
    return 0;
}

// Resolve the ancestor every time. A sibling can close or move between
// two events of one pointer grab, invalidating the previous branch.
bool resize_split(struct View* view, uint32_t edges, bool apply) {
    if (!view->tiled)
        return false;
    struct Output* output = view_output(view);
    struct wlr_cursor* cursor = view->desktop->input.cursor;
    for (struct Cell* cell = &view->tile; cell->parent; cell = &cell->parent->cell) {
        struct Split* branch = cell->parent;
        bool first = cell == branch->first;
        unsigned edge = branch->vertical ? (first ? WLR_EDGE_BOTTOM : WLR_EDGE_TOP)
                                         : (first ? WLR_EDGE_RIGHT : WLR_EDGE_LEFT);
        if (!(edges & edge) || !branch->first->min_w || !branch->last->min_w)
            continue;
        if (apply) {
            struct wlr_box box = branch->cell.box;
            double value = branch->vertical
                               ? (cursor->y - output->root->node.y - box.y) / box.height
                               : (cursor->x - output->root->node.x - box.x) / box.width;
            branch->ratio = value < 0 ? 0 : value > 1 ? 1 : value;
            reflow(view->space);
        }
        return true;
    }
    return false;
}
