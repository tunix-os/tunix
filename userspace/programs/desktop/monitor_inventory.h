// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once

#include "monitor_layout.h"

struct Desktop;

struct MonitorModes {
    struct tunix_display_metadata* items; ///< Current mode, then alternative timings.
    size_t count;
};

/// A point-in-time view. Keep mode identifiers inside the compositor.
struct MonitorInventory {
    struct MonitorLayout* layout;
    struct MonitorModes* modes;
};

/// Query each connector on the Wayland thread. Detect a change during the walk.
int read_monitors(struct Desktop*, struct MonitorInventory*);
/// Enumerate selectable modes for this inventory. Release the inventory on failure.
int read_monitor_modes(struct Desktop*, struct MonitorInventory*);
void release_monitors(struct MonitorInventory*);
/// Resolve a saved preference against current timings. Never install a stale ID.
int resolve_monitors(struct Desktop*, struct MonitorInventory*, struct MonitorLayout* saved);
/// Recheck the entire topology immediately before releasing any lease.
int test_monitors(struct Desktop*, struct MonitorLayout*);
