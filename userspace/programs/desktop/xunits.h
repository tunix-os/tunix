// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// X uses one integer pixel grid even on a mixed-density desktop. Shared
// edges are rounded symmetrically, including popup origins left of zero.
// Only final X protocol fields are clamped to the corresponding wire type.
static inline int64_t x11_pixels(int64_t logical, uint32_t scale120) {
    if (!scale120 || scale120 == 120)
        return logical;
    return (logical * scale120 + (logical < 0 ? -60 : 60)) / 120;
}

static inline int x11_logical(int pixels, uint32_t scale120) {
    if (!scale120 || scale120 == 120)
        return pixels;
    const int half = scale120 / 2;
    return ((int64_t)pixels * 120 + (pixels < 0 ? -half : half)) / scale120;
}

// Preserve the exact pixels chosen by an X client when several sizes
// map to the same logical width. Repeated configures must not drift.
static inline int64_t x11_extent(int logical, uint16_t current, uint32_t scale120) {
    if (current && x11_logical(current, scale120) == logical)
        return current;
    return x11_pixels(logical, scale120);
}
