// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Deliberately tiny DSO. The worker must be able to open this exact image
 * after confinement, unload it and use a new mapping on the next iteration. */
#include "presentation.h"

static __thread uint32_t runs;

uint32_t platform_pixel(uint32_t x, uint32_t y, unsigned frame) {
    ++runs;
    // Give the last frame its own stripe. A captured earlier frame cannot pass.
    if (y >= 72 && y < 108)
        return frame == tile_frames ? 0xff2ebc77 : 0xff237088;
    return 0xff000000 | (((x + frame) & 255) << 16) | (((y + frame) & 255) << 8) | ((x ^ y) & 255);
}

uint32_t platform_draw_count(void) {
    return runs;
}
