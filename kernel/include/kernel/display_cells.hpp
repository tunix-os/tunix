#pragma once
#include <stdint.h>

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
 * Cursor indices >= Cells mean hidden. The caller validates first/count. */
template <unsigned Cells, class Paint>
void update_cells(uint16_t (&cells)[Cells], unsigned& previous_cursor,
                  unsigned first, const uint16_t* source, unsigned count,
                  unsigned cursor, Paint paint) {
    const bool moved = previous_cursor != cursor;
    if (moved && previous_cursor < Cells)
        paint(previous_cursor, false);
    bool cursor_dirty = moved;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned cell = first + i;
        if (cells[cell] == source[i])
            continue;
        cells[cell] = source[i];
        if (cell == cursor)
            cursor_dirty = true;
        else
            paint(cell, false);
    }
    if (cursor < Cells && cursor_dirty)
        paint(cursor, true);
    previous_cursor = cursor;
}
}
