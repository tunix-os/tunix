// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include <wlr/types/wlr_xdg_dialog_v1.h>

// Zones are percentages of the usable area, excluding panels. Compute the
// two boundaries independently so adjacent zones share an exact pixel edge
// on odd-sized outputs. A zero width means stacking at the saved position.
bool parse_zone(const char* name, struct wlr_box* zone) {
    static const struct {
        const char* name;
        struct wlr_box percent;
    } common[] = {
        {"left", {0, 0, 50, 100}},
        {"right", {50, 0, 50, 100}},
        {"up", {0, 0, 100, 50}},
        {"down", {0, 50, 100, 50}},
        {"up-left", {0, 0, 50, 50}},
        {"up-right", {50, 0, 50, 50}},
        {"down-left", {0, 50, 50, 50}},
        {"down-right", {50, 50, 50, 50}},
        {"restore", {0}},
    };

    for (size_t i = 0; i < sizeof(common) / sizeof(*common); ++i) {
        if (!strcmp(common[i].name, name)) {
            *zone = common[i].percent;
            return true;
        }
    }
    int values[4];
    for (int i = 0; i < 4; ++i) {
        char* end;
        unsigned long n = strtoul(name, &end, 10);
        if (end == name || n > 100 || *end != (i == 3 ? '\0' : ','))
            return false;
        values[i] = n;
        if (i != 3)
            name = end + 1;
    }
    *zone = (struct wlr_box){values[0], values[1], values[2], values[3]};
    return zone->width && zone->height && zone->x + zone->width <= 100 &&
           zone->y + zone->height <= 100;
}

struct wlr_box zone_box(struct Output* output, struct wlr_box zone) {
    struct wlr_box work = output->usable;
    const int64_t w = work.width, h = work.height;
    int left = w * zone.x / 100, top = h * zone.y / 100;
    return (struct wlr_box){work.x + left, work.y + top, w * (zone.x + zone.width) / 100 - left,
                            h * (zone.y + zone.height) / 100 - top};
}

int snap(struct View* view, const char* name) {
    struct wlr_box zone;
    if (!parse_zone(name, &zone))
        return EINVAL;
    if (!view || view->background)
        return ENOENT;
    if (is_fullscreen(view))
        set_fullscreen(view, false);
    if (!view->maximized && wlr_box_equal(&zone, &view->zone))
        zone = (struct wlr_box){0};
    set_maximized(view, false);
    view->zone = zone;
    if (view->space->binary)
        view->floating_override = zone.width != 0;
    tile_changed(view);
    return 0;
}

void update_preview(struct View* view) {
    struct Input* input = &view->desktop->input;
    struct Output* output = view_output(view);
    const struct wlr_box b = output->bounds;
    double x = input->cursor->x - output->root->node.x;
    double y = input->cursor->y - output->root->node.y;
    // The target follows the title bar metric, independent of pixel scale.
    int edge = view->desktop->decor_theme.title_height / 2;
    int column = x < edge ? -1 : x >= b.width - edge ? 1 : 0;
    int row = y < edge ? -1 : y >= b.height - edge ? 1 : 0;
    input->preview_zone = NULL;
    if (column || row) {
        const char* names[3][3] = {
            {"up-left", "up", "up-right"},
            {"left", NULL, "right"},
            {"down-left", "down", "down-right"},
        };
        struct wlr_box zone;
        input->preview_zone = names[row + 1][column + 1];
        parse_zone(input->preview_zone, &zone);
        struct wlr_box rect = zone_box(output, zone);
        if (!input->preview) {
            const float tint[] = {0.06f, 0.19f, 0.29f, 0.40f};
            input->preview = wlr_scene_rect_create(&view->desktop->scene->tree, 1, 1, tint);
        }
        if (input->preview) {
            wlr_scene_rect_set_size(input->preview, rect.width, rect.height);
            wlr_scene_node_set_position(&input->preview->node, output->root->node.x + rect.x,
                                        output->root->node.y + rect.y);
        }
    }
    if (input->preview)
        wlr_scene_node_set_enabled(&input->preview->node, input->preview_zone != NULL);
}

int clamp_axis(int64_t value, int minimum, int maximum) {
    return value < minimum ? minimum : value > maximum ? maximum : value;
}

// All management geometry includes server chrome. Client constraints do not.
struct SizeHints size_hints(struct View* view) {
    const struct DecorationTheme* theme = &view->desktop->decor_theme;
    bool frame = framed(view);
    if (view->decoration && !is_fullscreen(view) && !view->background)
        frame = view->decoration->scheduled_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    const int x = frame ? 2 * theme->border : 0, y = frame ? x + theme->title_height : 0;
    const struct wlr_xdg_toplevel_state* client = &view->toplevel->current;
    int w = clamp_axis((int64_t)client->min_width + x, x + 1, INT_MAX);
    int h = clamp_axis((int64_t)client->min_height + y, y + 1, INT_MAX);
    return (struct SizeHints){
        w,
        h,
        client->max_width ? clamp_axis((int64_t)client->max_width + x, w, INT_MAX) : INT_MAX,
        client->max_height ? clamp_axis((int64_t)client->max_height + y, h, INT_MAX) : INT_MAX,
        x,
        y};
}

struct View* parent_view(struct View* view) {
    struct wlr_xdg_toplevel* parent = view->toplevel->parent;
    struct View* result = parent ? view_for_surface(parent->base->surface) : NULL;
    return result && !result->background ? result : NULL;
}

// Respect a modal dialog while it is mapped. wlroots rejects cycles in
// xdg_toplevel.set_parent. Walk iteratively even for deep dialog chains.
struct View* modal_target(struct View* view) {
    if (!view || view->background)
        return view;
    for (;;) {
        struct View *child, *next = view;
        wl_list_for_each(child, &view->space->recent, recent) {
            if (child->minimized || parent_view(child) != view)
                continue;
            struct wlr_xdg_dialog_v1* dialog =
                wlr_xdg_dialog_v1_try_from_wlr_xdg_toplevel(child->toplevel);
            if (dialog && dialog->modal) {
                next = child;
                break;
            }
        }
        if (next == view)
            return view;
        view = next;
    }
}

void place_window(struct View* view) {
    struct View* parent = parent_view(view);
    if (parent && parent->space != view->space)
        move_to_space(view, parent->space, false);
    const struct wlr_box work = view_output(view)->usable;
    const struct wlr_box anchor = parent ? parent->box : work;
    const struct SizeHints hints = size_hints(view);
    int w = clamp_axis((int64_t)anchor.width * 2 / 3, hints.min_w, hints.max_w);
    int h = clamp_axis((int64_t)anchor.height * 2 / 3, hints.min_h, hints.max_h);
    view->floating = (struct wlr_box){anchor.x + (anchor.width - w) / 2,
                                      anchor.y + (anchor.height - h) / 2, w, h};
    layout_view(view, true);
}
