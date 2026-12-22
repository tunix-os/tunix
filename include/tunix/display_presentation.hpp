// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/display_inventory.h>

namespace tunix::display {
using Damage = tunix_display_damage;

inline bool damage_inside(uint32_t width, uint32_t height, Damage r) {
    return r.width && r.height && r.x < width && r.y < height &&
           r.width <= width - r.x && r.height <= height - r.y;
}

/** One command slot bound at enrollment to one surface and output generation.
 * One producer fills content and rectangles before release-publishing sequence.
 * The owner never stores private authority, completion, or a pointer here.
 * Rectangle capacity comes from the admitted mapping and private reservation. */
struct PresentationSlot {
    uint64_t sequence;
    uint64_t content;
    uint32_t count;
    uint32_t flags;
    static constexpr uint32_t full = 1;
};

static_assert(sizeof(PresentationSlot) == 24 && sizeof(Damage) == 16);
}
