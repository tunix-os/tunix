// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "monitor_layout.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

struct MonitorLayout* monitor_layout_create(size_t count) {
    if (!count || count > (SIZE_MAX - sizeof(struct MonitorLayout)) / sizeof(struct MonitorChoice))
        return NULL;
    struct MonitorLayout* layout = calloc(1, sizeof(*layout) + count * sizeof(*layout->heads));
    if (layout)
        layout->count = count;
    return layout;
}

struct MonitorLayout* monitor_layout_copy(const struct MonitorLayout* layout) {
    struct MonitorLayout* next = monitor_layout_create(layout->count);
    if (next) {
        next->x11_native = layout->x11_native;
        memcpy(next->heads, layout->heads, layout->count * sizeof(*layout->heads));
    }
    return next;
}

struct MonitorChoice* monitor_find(struct MonitorLayout* layout, uint64_t id) {
    for (size_t i = 0; i < layout->count; ++i)
        if (layout->heads[i].id == id)
            return &layout->heads[i];
    return NULL;
}

struct MonitorChoice* monitor_primary(struct MonitorLayout* layout) {
    for (size_t i = 0; i < layout->count; ++i)
        if (layout->heads[i].role == MONITOR_PRIMARY)
            return &layout->heads[i];
    return NULL;
}

bool monitor_logical_size(const struct MonitorChoice* head, int* width, int* height) {
    if (!head->scale120 || head->transform > 3 || !head->mode.width || !head->mode.height ||
        head->mode.width > INT_MAX / 4 || head->mode.height > INT_MAX)
        return false;
    // Match wlr_output_effective_resolution, including its final truncation.
    // Using integer division here can make neighbors overlap by one pixel.
    const float scale = (float)head->scale120 / 120;
    float w = (head->transform & 1 ? head->mode.height : head->mode.width) / scale;
    float h = (head->transform & 1 ? head->mode.width : head->mode.height) / scale;
    if (w < 120 || h < 100 || w >= (float)INT_MAX || h >= (float)INT_MAX)
        return false; // Reserve space for the title bar and decision prompt.
    *width = (int)w;
    *height = (int)h;
    return true;
}

struct Box {
    int64_t left, top, right, bottom;
    size_t next;
    bool visited;
};

static int64_t overlap(int64_t a, int64_t b, int64_t c, int64_t d) {
    return (b < d ? b : d) - (a > c ? a : c);
}

static int check(struct MonitorLayout* layout, struct Box* boxes) {
    size_t primary = layout->count, active = 0;
    int64_t left = INT_MAX, top = INT_MAX, right = INT_MIN, bottom = INT_MIN;
    for (size_t i = 0; i < layout->count; ++i) {
        const struct MonitorChoice* head = &layout->heads[i];
        int width, height;
        if (!head->id || (unsigned)head->role > MONITOR_MIRROR ||
            monitor_find(layout, head->id) != head)
            return EINVAL;
        if (!monitor_logical_size(head, &width, &height))
            return ERANGE;
        if (!monitor_extended(head))
            continue;
        ++active;
        if (head->role == MONITOR_PRIMARY) {
            if (primary != layout->count)
                return EINVAL;
            primary = i;
        }
        struct Box* box = &boxes[i];
        box->left = head->x;
        box->top = head->y;
        box->right = box->left + width;
        box->bottom = box->top + height;
        if (box->left < left)
            left = box->left;
        if (box->top < top)
            top = box->top;
        if (box->right > right)
            right = box->right;
        if (box->bottom > bottom)
            bottom = box->bottom;
    }
    if (primary == layout->count)
        return EINVAL;
    if (right - left > INT_MAX || bottom - top > INT_MAX)
        return EOVERFLOW;

    // Breadth-first search from the primary. A shared corner is not enough
    // to move the pointer between monitors. No monitor-count bit mask.
    size_t last = primary;
    boxes[primary].visited = true;
    for (size_t i = primary;; i = boxes[i].next) {
        const struct Box* a = &boxes[i];
        --active;
        for (size_t j = 0; j < layout->count; ++j) {
            if (i == j || !monitor_extended(&layout->heads[j]))
                continue;
            struct Box* b = &boxes[j];
            int64_t dx = overlap(a->left, a->right, b->left, b->right);
            int64_t dy = overlap(a->top, a->bottom, b->top, b->bottom);
            if (dx > 0 && dy > 0)
                return EEXIST;
            if (!b->visited && ((!dx && dy > 0) || (!dy && dx > 0))) {
                boxes[last].next = j;
                b->visited = true;
                last = j;
            }
        }
        if (i == last)
            break;
    }
    if (active)
        return ENXIO;
    for (size_t i = 0; i < layout->count; ++i) {
        struct MonitorChoice* head = &layout->heads[i];
        if (monitor_extended(head)) {
            head->x -= left;
            head->y -= top;
        } else
            head->x = head->y = 0;
    }
    return 0;
}

int monitor_validate(struct MonitorLayout* layout) {
    if (!layout || !layout->count)
        return EINVAL;
    struct Box* boxes = calloc(layout->count, sizeof(*boxes));
    if (!boxes)
        return ENOMEM;
    int error = check(layout, boxes);
    free(boxes);
    return error;
}
