// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>
#include <tunix/display_metadata.h>

/** Private, revision-pinned index. Connector ordinals only address queries
 * within this snapshot. A surviving lease is identified by its provider and
 * opaque output identity, including when the provider compacts its list. */
struct NativeTarget {
    struct tunix_display_metadata mode;
    unsigned connector;
    struct NativeDesktop* head;
};

struct NativeTopology {
    unsigned count;
    struct NativeTarget targets[];
};

static inline int compare_targets(const void* a, const void* b) {
    const struct NativeTarget* left = (const struct NativeTarget*)a;
    const struct NativeTarget* right = (const struct NativeTarget*)b;
    return (left->mode.output > right->mode.output) - (left->mode.output < right->mode.output);
}

/** Reject duplicate identities before touching any lease. */
static inline bool index_targets(struct NativeTopology* snapshot) {
    qsort(snapshot->targets, snapshot->count, sizeof(struct NativeTarget), compare_targets);
    for (unsigned i = 1; i < snapshot->count; ++i)
        if (snapshot->targets[i - 1].mode.output == snapshot->targets[i].mode.output)
            return false;
    return true;
}

static inline struct NativeTarget* find_target(struct NativeTopology* snapshot, uint64_t id) {
    struct NativeTarget key = {};
    key.mode.output = id;
    return (struct NativeTarget*)bsearch(&key, snapshot->targets, snapshot->count,
                                         sizeof(struct NativeTarget), compare_targets);
}

/** A watched output must expose the exact mode the provider will open.
 * An unrelated revision change may leave an existing lease usable. */
static inline bool same_target(const struct tunix_display_metadata* a,
                               const struct tunix_display_metadata* b) {
    return a->provider == b->provider && a->output == b->output && a->timing == b->timing &&
           a->width == b->width && a->height == b->height && a->refresh_mhz == b->refresh_mhz &&
           a->physical_width_mm == b->physical_width_mm &&
           a->physical_height_mm == b->physical_height_mm && a->flags == b->flags &&
           a->render_provider == b->render_provider && a->import_layouts == b->import_layouts;
}
