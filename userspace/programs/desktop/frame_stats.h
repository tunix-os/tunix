// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include "native.h"
#include <pixman.h>

/// Optional per-head diagnostics. Only the Wayland thread touches the totals.
/// Pixels are logical work estimates, not bus transactions or GPU bandwidth.
struct FrameStats {
    bool enabled;
    uint64_t frames, direct, partial, delayed, peer_frames;
    uint64_t damaged, area, submitted, export_pixels;
    uint64_t paint_ns, export_ns, wait_ns, direct_ns, max_ns;
};

/// Sum the non-overlapping boxes of the visible damage in buffer coordinates.
uint64_t damaged_pixels(const pixman_region32_t* region, uint64_t area);
/// Charge a retired submission exactly once. Times use CLOCK_MONOTONIC.
void account_frame(struct FrameStats*, const struct NativeFrameTiming*, uint64_t area,
                   uint64_t damaged, uint64_t submitted, bool accelerated, bool direct);
/// Emit one machine-readable record per output, away from the paint loop.
void report_frames(const struct FrameStats*, const char* output);
