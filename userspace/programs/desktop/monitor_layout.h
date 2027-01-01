// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <tunix/display_desktop.h>

enum MonitorRole { MONITOR_OFF, MONITOR_PRIMARY, MONITOR_EXTEND, MONITOR_MIRROR };

/** One checked desktop choice. id is a compositor-local slot. mode is
 * private to this provider revision. Only sink hints and user preferences
 * are persisted. Rotation follows the wl_output transform convention. */
struct MonitorChoice {
    uint64_t id;
    struct tunix_display_sink sink;
    struct tunix_display_metadata mode;
    enum MonitorRole role;
    int x, y; ///< Logical pixels, normalized to a nonnegative virtual root.
    uint32_t scale120, transform;
};

struct MonitorLayout {
    bool x11_native;
    size_t count;
    struct MonitorChoice heads[];
};

/** Demand-sized snapshot, owned by the caller. */
struct MonitorLayout* monitor_layout_create(size_t count);
struct MonitorLayout* monitor_layout_copy(const struct MonitorLayout* layout);
struct MonitorChoice* monitor_find(struct MonitorLayout* layout, uint64_t id);
struct MonitorChoice* monitor_primary(struct MonitorLayout* layout);

/** Check all dimensions, ownership of the primary role, overlap and edge
 * reachability. Normalize origins on success. Returns errno or zero. */
int monitor_validate(struct MonitorLayout* layout);
bool monitor_logical_size(const struct MonitorChoice*, int* width, int* height);

/** Save or restore a topology-specific preference set. Restoration never
 * supplies a timing ID. The caller must resolve it in a fresh inventory. */
int monitor_save(const struct MonitorLayout*);
int monitor_load(struct MonitorLayout*);

static inline bool monitor_extended(const struct MonitorChoice* choice) {
    return choice->role == MONITOR_PRIMARY || choice->role == MONITOR_EXTEND;
}
