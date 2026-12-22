// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"

// The overview is modal on this seat. Each live monitor retains its own
// selection. Cards refer to objects by non-recycled IDs, since outputs,
// workspaces and clients can disappear between a button press and release.
struct Overview {
    struct Output* focus;
    struct wl_event_source* refresh;
    uint64_t held;
    double down_x, down_y;
    struct wlr_scene_tree* drag;
};

struct Deck {
    struct wlr_scene_tree *tree, *grid;
    struct wl_list cards;
    uint64_t space, view, start;
    int shift;
};

struct Card {
    struct wl_list link;
    struct wlr_box box;
    struct wlr_scene_rect* border;
    struct wlr_scene_buffer* preview;
    uint64_t space, view;
};

static const float canvas[] = {.035f, .051f, .075f, 1};
static const float outline[] = {.16f, .21f, .27f, 1};
static const float body[] = {.064f, .088f, .121f, 1};
static const float highlight[] = {.55f, .71f, .84f, 1};

static struct Workspace* find_space(struct Output* output, uint64_t id) {
    struct Workspace* space;
    wl_list_for_each(space, &output->spaces, link) if (space->id == id) return space;
    return NULL;
}

static struct View* find_view(struct Desktop* desktop, uint64_t id) {
    if (!id)
        return NULL;
    struct View* view;
    wl_list_for_each(view, &desktop->views,
                     link) if (view->id == id && view->space &&
                               view->toplevel->base->surface->mapped) return view;
    return NULL;
}

static bool label(struct Output* out, struct wlr_scene_tree* parent, const char* text, uint32_t ink,
                  int x, int y, int width, int height) {
    struct wlr_scene_buffer* line = wlr_scene_buffer_create(parent, NULL);
    if (!line || !label_buffer(out->desktop, line, text, ink, width, height, CLIP_LABEL))
        return false;
    wlr_scene_node_set_position(&line->node, x, y);
    return true;
}

static struct Card* card(struct Output* out, struct wlr_box box, struct Workspace* space,
                         struct View* view, const char* title) {
    struct Deck* deck = out->deck;
    struct wlr_scene_tree* parent = view ? deck->grid : deck->tree;
    struct Card* c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    wl_list_insert(&deck->cards, &c->link);
    c->box = box;
    c->space = space->id;
    c->view = view ? view->id : 0;
    bool marked = view ? view->id == deck->view : deck->space == space->id;
    const float* ink =
        out->desktop->overview->focus == out ? out->desktop->decor_theme.accent : highlight;
    c->border = wlr_scene_rect_create(parent, box.width, box.height, marked ? ink : outline);
    struct wlr_scene_rect* base =
        wlr_scene_rect_create(parent, box.width - 4, box.height - 4, body);
    if (!c->border || !base)
        return NULL;
    wlr_scene_node_set_position(&c->border->node, box.x, box.y);
    wlr_scene_node_set_position(&base->node, box.x + 2, box.y + 2);
    int y = box.y + box.height - 34;
    if (!label(out, parent, title, marked ? 0xf1f8ff : 0xa9bcd2, box.x + 12, y, box.width - 24, 32))
        return NULL;
    return c;
}

// A preview shares the already imported client texture. No readback,
// output membership or frame callbacks are attached to this extra node.
// The client may replace its buffer while the overview is visible.
static void preview(struct Output* out, struct Card* c, struct wlr_surface* surface) {
    if (!surface->buffer || !surface->buffer->texture)
        return;
    int w = surface->current.width, h = surface->current.height;
    int max_w = c->box.width - 20, max_h = c->box.height - 48;
    if (w <= 0 || h <= 0 || max_w <= 0 || max_h <= 0)
        return;
    if ((int64_t)w * max_h > (int64_t)h * max_w) {
        h = (int64_t)h * max_w / w;
        w = max_w;
    } else {
        w = (int64_t)w * max_h / h;
        h = max_h;
    }
    if (!w || !h)
        return;
    if (!c->preview)
        c->preview = wlr_scene_buffer_create(out->deck->grid, NULL);
    if (!c->preview)
        return;
    struct wlr_fbox src;
    wlr_surface_get_buffer_source_box(surface, &src);
    wlr_scene_buffer_set_buffer(c->preview, &surface->buffer->base);
    wlr_scene_buffer_set_source_box(c->preview, &src);
    wlr_scene_buffer_set_transform(c->preview, surface->current.transform);
    wlr_scene_buffer_set_dest_size(c->preview, w, h);
    wlr_scene_node_set_position(&c->preview->node, c->box.x + (c->box.width - w) / 2,
                                c->box.y + 9 + (max_h - h) / 2);
}

void preview_commit(struct View* view) {
    struct Output* out = view_output(view);
    if (!out->deck || !view->space || out->deck->space != view->space->id)
        return;
    struct Card* c;
    wl_list_for_each(c, &out->deck->cards, link) if (c->view == view->id) {
        preview(out, c, view->toplevel->base->surface);
        break;
    }
}

static void clear(struct Deck* deck) {
    if (deck->tree) {
        wlr_scene_node_destroy(&deck->tree->node);
        deck->tree = deck->grid = NULL;
    }
    struct Card *c, *next;
    wl_list_for_each_safe(c, next, &deck->cards, link) {
        wl_list_remove(&c->link);
        free(c);
    }
}

static bool strip(struct Output* out, struct Workspace* selected, int margin) {
    size_t count = 0, index = 0;
    struct Workspace* space;
    wl_list_for_each(space, &out->spaces, link) {
        if (space == selected)
            index = count;
        count++;
    }
    // Page both axes by geometry. Keyboard navigation and scrolling can
    // reach any workspace, including the trailing empty one.
    int room = out->bounds.width - 2 * margin;
    size_t shown = room / 170 ?: 1;
    if (shown > count)
        shown = count;
    size_t first = index / shown * shown;
    int pitch = room / shown;
    if (pitch > 280)
        pitch = 280;
    int x = margin;
    size_t n = 0;
    wl_list_for_each(space, &out->spaces, link) {
        if (n++ < first)
            continue;
        if (n > first + shown)
            break;
        char* title = NULL;
        if (asprintf(&title, "%zu%s   %s", n, space->pinned ? " *" : "",
                     space->name ?: (space->residents ? "Workspace" : "Empty")) < 0)
            return false;
        struct wlr_box box = {x, 46, pitch - 8, 36};
        struct Card* entry = card(out, box, space, NULL, title);
        free(title);
        if (!entry)
            return false;
        x += pitch;
    }
    return true;
}

static bool grid(struct Output* out, struct Workspace* space, int margin) {
    struct Deck* deck = out->deck;
    size_t count = 0, index = 0;
    struct View* view;
    bool found = false;
    wl_list_for_each(view, &space->recent, recent) {
        if (view->id == deck->view) {
            found = true;
            index = count;
        }
        count++;
    }
    if (!count) {
        deck->view = 0;
        return label(out, deck->grid, "Empty workspace    ·    drop a window here", 0x9db1ca,
                     margin, out->bounds.height / 2, out->bounds.width - 2 * margin, 36);
    }
    int width = out->bounds.width - 2 * margin;
    int height = out->bounds.height - 140;
    size_t columns = 1;
    size_t capacity_x = width / 270 ?: 1;
    size_t capacity_y = height / 176 ?: 1;
    while (columns < capacity_x &&
           ((columns * columns * height * 3 < count * width * 2) || columns * capacity_y < count))
        columns++;
    if (columns > count)
        columns = count;
    size_t rows = (count + columns - 1) / columns;
    if (rows > capacity_y)
        rows = capacity_y;
    size_t page = rows * columns, first = index / page * page;
    int dx = width / columns, dy = height / rows;
    size_t n = 0;
    wl_list_for_each(view, &space->recent, recent) {
        if (n++ < first)
            continue;
        size_t i = n - first - 1;
        if (i >= page)
            break;
        if (!found && !i)
            deck->view = view->id;
        const char* title = view->toplevel->title ?: view->toplevel->app_id ?: "Untitled";
        struct wlr_box box = {margin + (int)(i % columns) * dx, 100 + (int)(i / columns) * dy,
                              dx - 10, dy - 10};
        struct Card* tile = card(out, box, space, view, title);
        if (!tile)
            return false;
        preview(out, tile, view->toplevel->base->surface);
    }
    return true;
}

static bool render(struct Output* out) {
    struct Deck* deck = out->deck;
    clear(deck);
    struct Workspace* space = find_space(out, deck->space) ?: out->active;
    deck->space = space->id;
    int width = out->bounds.width, height = out->bounds.height;
    if (width < 144 || height < 212)
        return false;
    int margin = width >= 600 ? 32 : 12;
    deck->tree = wlr_scene_tree_create(&out->desktop->scene->tree);
    if (!deck->tree)
        return false;
    wlr_scene_node_set_position(&deck->tree->node, out->root->node.x, out->root->node.y);
    char* title = NULL;
    int spaces = wl_list_length(&out->spaces);
    int windows = wl_list_length(&space->recent);
    if (asprintf(&title,
                 "TVVT     /     Monitor %llu      ·      %d workspace%s      ·      %d window%s",
                 (unsigned long long)out->id, spaces, spaces == 1 ? "" : "s", windows,
                 windows == 1 ? "" : "s") < 0)
        return false;
    bool ok = wlr_scene_rect_create(deck->tree, width, height, canvas) &&
              label(out, deck->tree, title, 0xd9eaff, margin, 6, width - 2 * margin, 32);
    free(title);
    if (!ok || !strip(out, space, margin))
        return false;
    deck->grid = wlr_scene_tree_create(deck->tree);
    if (!deck->grid || !grid(out, space, margin))
        return false;
    return label(out, deck->tree,
                 "← →  Workspace       Tab  Window       PgUp PgDn  Monitor       "
                 "Shift  Move       Enter  Open       Esc  Back",
                 0x9db1ca, margin, height - 38, width - 2 * margin, 30);
}

void close_overview(struct Desktop* desktop) {
    struct Overview* overview = desktop->overview;
    if (!overview)
        return;
    desktop->overview = NULL;
    if (overview->refresh)
        wl_event_source_remove(overview->refresh);
    if (overview->drag)
        wlr_scene_node_destroy(&overview->drag->node);
    struct Output* out;
    wl_list_for_each(out, &desktop->outputs, link) {
        if (out->deck) {
            clear(out->deck);
            free(out->deck);
            out->deck = NULL;
        }
    }
    free(overview);
    if (desktop->running && !desktop->idle.locking && !desktop->idle.parked) {
        schedule_spaces(desktop);
        keyboard_focus(desktop, desktop->input.layer_focus);
        update_pointer(desktop, probe_clock() / 1000000);
    }
}

bool animate_cards(struct Output* output, uint64_t now) {
    struct Deck* deck = output->deck;
    if (!deck || !deck->start || !deck->grid)
        return false;
    const uint64_t duration = 125000000;
    uint64_t age = now - deck->start;
    float distance = (age >= duration || output->desktop->appearance.reduced_motion)
                         ? 0
                         : 1.f - (float)age / duration;
    distance *= distance;
    deck->shift = 9 * distance;
    wlr_scene_node_set_position(&deck->grid->node, 0, deck->shift);
    struct Card* c;
    wl_list_for_each(c, &deck->cards, link) if (c->preview)
        wlr_scene_buffer_set_opacity(c->preview, 1.f - .4f * distance);
    if (!distance)
        deck->start = 0;
    return distance > 0;
}

static void refresh(void* opaque) {
    struct Desktop* desktop = opaque;
    struct Overview* overview = desktop->overview;
    overview->refresh = NULL;
    struct Output* out;
    wl_list_for_each(out, &desktop->outputs, link) {
        if (!out->wlr)
            continue;
        if (!out->deck || !render(out)) {
            close_overview(desktop);
            return;
        }
        animate_cards(out, probe_clock());
    }
    if (overview->drag)
        wlr_scene_node_raise_to_top(&overview->drag->node);
}

void refresh_overview(struct Desktop* desktop) {
    struct Overview* overview = desktop->overview;
    if (overview && !overview->refresh) {
        overview->refresh =
            wl_event_loop_add_idle(wl_display_get_event_loop(desktop->display), refresh, desktop);
        if (!overview->refresh)
            close_overview(desktop);
    }
}

int toggle_overview(struct Desktop* desktop) {
    if (desktop->overview) {
        close_overview(desktop);
        return 0;
    }
    struct Input* input = &desktop->input;
    if (!desktop->running || !desktop->current || !desktop->current->wlr || desktop->prompt ||
        desktop->region || desktop->idle.blanked || desktop->idle.locking || desktop->idle.parked ||
        input->grab || input->grab_button || input->seat->pointer_state.button_count ||
        wlr_seat_pointer_has_grab(input->seat) || wlr_seat_keyboard_has_grab(input->seat))
        return EBUSY;
    desktop->overview = calloc(1, sizeof(*desktop->overview));
    if (!desktop->overview)
        return ENOMEM;
    desktop->overview->focus = desktop->current;
    finish_cycle(desktop);
    struct Output* out;
    wl_list_for_each(out, &desktop->outputs, link) {
        if (!out->wlr)
            continue;
        stop_transition(out);
        out->deck = calloc(1, sizeof(*out->deck));
        if (!out->deck) {
            close_overview(desktop);
            return ENOMEM;
        }
        wl_list_init(&out->deck->cards);
        out->deck->space = out->active->id;
        if (input->focus && input->focus->space == out->active)
            out->deck->view = input->focus->id;
        out->deck->start = probe_clock();
    }
    wlr_seat_keyboard_notify_clear_focus(input->seat);
    wlr_seat_pointer_notify_clear_focus(input->seat);
    wlr_cursor_set_xcursor(input->cursor, input->theme, "default");
    refresh(desktop);
    return desktop->overview ? 0 : ENOMEM;
}

static void open_card(struct Output* out) {
    struct Desktop* desktop = out->desktop;
    struct Workspace* space = find_space(out, out->deck->space);
    struct View* view = find_view(desktop, out->deck->view);
    close_overview(desktop);
    if (!space)
        return;
    if (!view || view->space != space)
        select_workspace(space);
    else {
        if (space->full && space->full != view)
            set_fullscreen(space->full, false);
        set_minimized(view, false);
        focus_view(desktop, view);
    }
}

static struct wl_list* step(struct wl_list* list, struct wl_list* item, bool back) {
    struct wl_list* next = back ? item->prev : item->next;
    if (next == list)
        next = back ? list->prev : list->next;
    return next;
}

static void choose(struct Output* out, struct Workspace* space, uint64_t move) {
    if (!space)
        return;
    struct Desktop* desktop = out->desktop;
    struct View* view = find_view(desktop, move);
    if (view)
        move_to_space(view, space, false);
    if (out->deck->space != space->id || desktop->overview->focus != out) {
        out->deck->space = space->id;
        out->deck->view = 0;
        out->deck->start = probe_clock();
        desktop->overview->focus = out;
    }
    if (view)
        out->deck->view = move;
    refresh_overview(desktop);
}

static void adjacent(struct Output* out, bool back, bool move) {
    struct Workspace* space = find_space(out, out->deck->space) ?: out->active;
    struct wl_list* next = step(&out->spaces, &space->link, back);
    struct Workspace* target = wl_container_of(next, target, link);
    choose(out, target, move ? out->deck->view : 0);
}

void overview_key(struct Desktop* desktop, xkb_keysym_t key, uint32_t mods) {
    struct Overview* overview = desktop->overview;
    struct Output* out = overview->focus;
    bool shift = mods & WLR_MODIFIER_SHIFT;
    if (key == XKB_KEY_Escape) {
        close_overview(desktop);
    } else if (key == XKB_KEY_Return || key == XKB_KEY_KP_Enter) {
        open_card(out);
    } else if (key == XKB_KEY_Left || key == XKB_KEY_Right) {
        adjacent(out, key == XKB_KEY_Left, shift);
    } else if (key == XKB_KEY_Tab || key == XKB_KEY_Up || key == XKB_KEY_Down) {
        struct Workspace* space = find_space(out, out->deck->space);
        if (!space || wl_list_empty(&space->recent))
            return;
        struct View* view = find_view(desktop, out->deck->view);
        struct wl_list* next =
            step(&space->recent, view && view->space == space ? &view->recent : &space->recent,
                 key == XKB_KEY_Up || (key == XKB_KEY_Tab && shift));
        view = wl_container_of(next, view, recent);
        out->deck->view = view->id;
        refresh_overview(desktop);
    } else if (key == XKB_KEY_Page_Up || key == XKB_KEY_Page_Down) {
        struct Output* target = out;
        do {
            struct wl_list* next = step(&desktop->outputs, &target->link, key == XKB_KEY_Page_Up);
            target = wl_container_of(next, target, link);
        } while (!target->wlr);
        choose(target, find_space(target, target->deck->space), shift ? out->deck->view : 0);
    }
}

static struct Output* under_cursor(struct Desktop* desktop) {
    struct wlr_cursor* cursor = desktop->input.cursor;
    struct wlr_output* wlr = wlr_output_layout_output_at(desktop->layout, cursor->x, cursor->y);
    return wlr ? wlr->data : NULL;
}

static struct Card* hit(struct Output* out) {
    struct wlr_cursor* cursor = out->desktop->input.cursor;
    struct Card* c;
    wl_list_for_each(c, &out->deck->cards, link) {
        int dy = c->view ? out->deck->shift : 0;
        if (wlr_box_contains_point(&c->box, cursor->x - out->root->node.x,
                                   cursor->y - out->root->node.y - dy))
            return c;
    }
    return NULL;
}

void overview_scroll(struct Desktop* desktop, bool back) {
    struct Output* out = under_cursor(desktop);
    if (out && out->deck)
        adjacent(out, back, false);
}

void overview_motion(struct Desktop* desktop) {
    struct Overview* overview = desktop->overview;
    struct wlr_cursor* cursor = desktop->input.cursor;
    if (!overview->held)
        return;
    if (!overview->drag) {
        double dx = cursor->x - overview->down_x, dy = cursor->y - overview->down_y;
        if (dx * dx + dy * dy < 25)
            return;
        overview->drag = wlr_scene_tree_create(&desktop->scene->tree);
        if (!overview->drag)
            return;
        wlr_scene_rect_create(overview->drag, 120, 32, desktop->decor_theme.accent);
        label(overview->focus, overview->drag, "Move window", 0x091119, 10, 0, 100, 32);
    }
    wlr_scene_node_set_position(&overview->drag->node, cursor->x + 10, cursor->y + 10);
}

void overview_click(struct Desktop* desktop, bool press) {
    struct Overview* overview = desktop->overview;
    struct Output* out = under_cursor(desktop);
    struct Card* c = out && out->deck ? hit(out) : NULL;
    if (press) {
        if (!c)
            return;
        bool selected = overview->focus == out && out->deck->space == c->space;
        if (!c->view) {
            if (selected)
                open_card(out);
            else
                choose(out, find_space(out, c->space), 0);
            return;
        }
        overview->held = c->view;
        overview->down_x = desktop->input.cursor->x;
        overview->down_y = desktop->input.cursor->y;
        overview->focus = out;
        out->deck->view = c->view;
        refresh_overview(desktop);
        return;
    }
    uint64_t held = overview->held;
    overview->held = 0;
    if (overview->drag) {
        wlr_scene_node_destroy(&overview->drag->node);
        overview->drag = NULL;
        if (out && out->deck)
            choose(out, find_space(out, c ? c->space : out->deck->space), held);
    } else if (held && c && held == c->view)
        open_card(out);
}
