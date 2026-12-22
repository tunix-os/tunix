// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/terminal_cursor.h>

namespace kernel::display::detail {
/** Write one RGB pixel without touching row padding or neighboring pixels.
 * Naturally aligned 32-bit modes use one MMIO store; packed 24-bit and
 * unaligned modes retain byte access. Cache/mapping policy is unchanged. */
inline void store_pixel(volatile uint8_t* target, unsigned bytes, uint32_t color) {
    if (bytes == 4 && !(reinterpret_cast<uintptr_t>(target) & 3)) {
        *reinterpret_cast<volatile uint32_t*>(target) = color;
        return;
    }
    for (unsigned byte = 0; byte < bytes; ++byte)
        target[byte] = uint8_t(color >> (byte * 8));
}

/** Apply a validated cell range while the display writer gate is held.
 * The painter reads the updated base cell and adds a cursor overlay. An
 * unchanged cursor is repainted only when its underlying cell changes;
 * repeated dirty-row submissions must not cause redundant framebuffer I/O.
 * Paint receives TU_CURSOR_NONE for base cells, otherwise the selected shape.
 * Cursor indices >= cell_count mean hidden. The caller validates first/count/shape. */
template <class Cell, class Paint>
void update_cells(Cell* cells, unsigned cell_count, unsigned& previous_cursor,
                  unsigned& previous_shape, unsigned first, const Cell* source, unsigned count,
                  unsigned cursor, unsigned shape, Paint paint) {
    const bool moved = previous_cursor != cursor || previous_shape != shape;
    if (moved && previous_cursor < cell_count && previous_cursor != cursor)
        paint(previous_cursor, TU_CURSOR_NONE);
    bool cursor_dirty = moved;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned cell = first + i;
        if (cells[cell] == source[i])
            continue;
        cells[cell] = source[i];
        if (cell == cursor)
            cursor_dirty = true;
        else
            paint(cell, TU_CURSOR_NONE);
    }
    if (cursor < cell_count && cursor_dirty)
        paint(cursor, shape);
    previous_cursor = cursor;
    previous_shape = shape;
}
}
