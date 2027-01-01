// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "desktop.h"
#include "monitor_inventory.h"

void release_monitors(struct MonitorInventory* inventory) {
    if (inventory->modes)
        for (size_t i = 0; i < inventory->layout->count; ++i)
            free(inventory->modes[i].items);
    free(inventory->modes);
    free(inventory->layout);
    *inventory = (struct MonitorInventory){0};
}

static int read_modes(struct Output* output, struct MonitorModes* modes,
                      const struct tunix_display_metadata* current) {
    size_t count =
        output->native && (current->flags & TU_DISPLAY_DESKTOP_MODES) ? current->modes : 0;
    modes->items = calloc(count + 1, sizeof(*modes->items));
    if (!modes->items)
        return ENOMEM;
    modes->items[modes->count++] = *current;
    for (size_t i = 0; i < count; ++i) {
        struct tunix_display_metadata mode;
        int error = native_query_mode(output->native, i, &mode);
        if (error)
            return error;
        if (mode.revision != current->revision || mode.modes != count)
            return ESTALE;
        if (mode.timing == current->timing && mode.width == current->width &&
            mode.height == current->height)
            continue;
        modes->items[modes->count++] = mode;
    }
    return 0;
}

static int read_head(struct Output* output, struct MonitorChoice* head) {
    struct wlr_output* wlr = connector(output);
    head->id = output->id;
    head->role = !output->wlr ? (output->mirror ? MONITOR_MIRROR : MONITOR_OFF)
                 : output == output->desktop->primary ? MONITOR_PRIMARY
                                                      : MONITOR_EXTEND;
    head->x = output->wlr ? output->root->node.x : 0;
    head->y = output->wlr ? output->root->node.y : 0;
    head->scale120 = wlr->scale * 120 + .5f;
    head->transform = wlr->transform;
    if (output->native) {
        head->mode = *native_current_mode(output->native);
        int error = native_test_mode(output->native, &head->mode, &head->sink);
        if (error)
            return error;
    } else {
        head->mode.width = wlr->width;
        head->mode.height = wlr->height;
        head->mode.refresh_mhz = wlr->refresh;
        head->mode.flags = TU_DISPLAY_CONNECTED | TU_DISPLAY_PREFERRED_MODE;
    }
    return 0;
}

int read_monitors(struct Desktop* desktop, struct MonitorInventory* inventory) {
    size_t count = 0;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link)
        count += connector(output) != NULL;
    if (!count)
        return ENODEV;
    inventory->layout = monitor_layout_create(count);
    if (!inventory->layout)
        return ENOMEM;
    inventory->layout->x11_native = desktop->x11_native;
    size_t i = 0;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!connector(output))
            continue;
        int error = read_head(output, &inventory->layout->heads[i]);
        if (error) {
            release_monitors(inventory);
            return error;
        }
        ++i;
    }
    return 0;
}

// The fast path for a new login or a dock without saved preferences
// needs only current geometry and identity. Enumerating timings requires
// additional driver queries. Share them across clients of one snapshot.
int read_monitor_modes(struct Desktop* desktop, struct MonitorInventory* inventory) {
    size_t count = inventory->layout->count;
    inventory->modes = calloc(count, sizeof(*inventory->modes));
    if (!inventory->modes)
        return ENOMEM;
    size_t i = 0;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!connector(output))
            continue;
        if (i == count || inventory->layout->heads[i].id != output->id)
            return ESTALE;
        int error = read_modes(output, &inventory->modes[i], &inventory->layout->heads[i].mode);
        if (error)
            return error;
        ++i;
    }
    return i == count ? 0 : ESTALE;
}

// Resolve only an unambiguous match. Prefer an actual provider timing over
// synthesized dimensions and use the preferred bit to distinguish otherwise
// identical timings. A virtual custom mode inherits the provider's cadence.
static int resolve_mode(struct tunix_display_metadata* choice, const struct MonitorModes* modes) {
    const struct tunix_display_metadata* best = NULL;
    unsigned score = 0;
    bool ambiguous = false;
    for (size_t i = 0; i < modes->count; ++i) {
        const struct tunix_display_metadata* mode = &modes->items[i];
        if (choice->refresh_mhz != mode->refresh_mhz)
            continue;
        bool exact = choice->width == mode->width && choice->height == mode->height;
        if (!exact && !(mode->flags & TU_DISPLAY_CUSTOM_MODE))
            continue;
        unsigned candidate =
            (exact ? 3 : 1) + !((mode->flags ^ choice->flags) & TU_DISPLAY_PREFERRED_MODE);
        if (candidate > score) {
            score = candidate;
            best = mode;
            ambiguous = false;
        } else if (candidate == score && best->timing != mode->timing)
            ambiguous = true;
    }
    if (!best || ambiguous)
        return ENOTSUP;
    uint32_t w = choice->width, h = choice->height;
    *choice = *best;
    if (w != best->width || h != best->height)
        choice->flags &= ~TU_DISPLAY_PREFERRED_MODE;
    choice->width = w;
    choice->height = h;
    return 0;
}

int resolve_monitors(struct Desktop* desktop, struct MonitorInventory* inventory,
                     struct MonitorLayout* saved) {
    if (saved->count != inventory->layout->count)
        return ESTALE;
    int error = read_monitor_modes(desktop, inventory);
    if (error)
        return error;
    for (size_t i = 0; i < saved->count; ++i) {
        struct MonitorChoice* head = &saved->heads[i];
        if (head->id != inventory->layout->heads[i].id)
            return ESTALE;
        error = resolve_mode(&head->mode, &inventory->modes[i]);
        if (error)
            return error;
    }
    return 0;
}

int test_monitors(struct Desktop* desktop, struct MonitorLayout* layout) {
    int error = monitor_validate(layout);
    if (error)
        return error;
    size_t count = 0, visible = 0;
    struct Output* output;
    wl_list_for_each(output, &desktop->outputs, link) {
        if (!connector(output))
            continue;
        ++count;
        const struct MonitorChoice* head = monitor_find(layout, output->id);
        if (!head)
            return ESTALE;
        if (monitor_extended(head) && ++visible > scene_output_capacity)
            return ENOSPC;
        if (head->role == MONITOR_OFF && !(head->mode.flags & TU_DISPLAY_RETIRE_BLANKS))
            return ENOTSUP;
        if (output->native) {
            struct tunix_display_sink sink = {0};
            error = native_test_mode(output->native, &head->mode, &sink);
            if (error)
                return error;
            if (head->sink.identity != sink.identity || head->sink.connector != sink.connector)
                return ESTALE;
        } else if (head->mode.width != (unsigned)connector(output)->width ||
                   head->mode.height != (unsigned)connector(output)->height)
            return ESTALE;
    }
    return count == layout->count ? 0 : ESTALE;
}
