// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// Only the supervising process loads the Wayland client. The confined worker
// receives memory, never a desktop connection or a graphics device capability.
// Use two non-overlapping slots in a size-sealed file. The supervisor waits
// for release before allowing the worker to touch a previously submitted slot.
enum {
    tile_frames = 16,
    tile_period = 64,
    tile_width = 320,
    tile_height = 180,
    tile_pixels = tile_width * tile_height,
    slots = 2,
    tile_bytes = tile_pixels * sizeof(uint32_t),
    pool_bytes = slots * tile_bytes
};

struct presentation {
    void (*open)(int fd);
    void (*prepare)(unsigned slot);
    void (*submit)(unsigned slot);
    void (*close)(void);
};
