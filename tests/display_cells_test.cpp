// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/display_cells.hpp>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

int main() {
    using namespace kernel::display::detail;
    alignas(8) uint8_t pixels[32];
    for (unsigned bytes : {3u, 4u})
        for (unsigned offset = 0; offset < 8; ++offset) {
            memset(pixels, 0xa5, sizeof(pixels));
            store_pixel(pixels + offset, bytes, 0x12345678);
            for (unsigned i = 0; i < sizeof(pixels); ++i)
                assert(pixels[i] == (i >= offset && i < offset + bytes
                                         ? uint8_t(0x12345678 >> ((i - offset) * 8))
                                         : 0xa5));
        }
    uint16_t cells[8]{};
    uint16_t rendered[8]{};
    unsigned overlay[8];
    for (auto& shape : overlay)
        shape = TU_CURSOR_NONE;
    unsigned previous = 8, previous_shape = TU_CURSOR_UNDERLINE, paints = 0;
    auto paint = [&](unsigned cell, unsigned cursor) {
        ++paints;
        rendered[cell] = cells[cell];
        overlay[cell] = cursor;
    };
    auto update = [&](unsigned first, const uint16_t* source, unsigned count, unsigned cursor,
                      unsigned shape = TU_CURSOR_UNDERLINE) {
        paints = 0;
        update_cells(cells, 8, previous, previous_shape, first, source, count, cursor, shape,
                     paint);
        for (unsigned i = 0; i < 8; ++i)
            assert(rendered[i] == cells[i] &&
                   overlay[i] == (cursor == i ? shape : unsigned(TU_CURSOR_NONE)));
        assert(paints <= count + 2);
    };
    update(0, cells, 8, 3);
    assert(paints == 1);
    update(0, cells, 8, 3);
    assert(paints == 0); // Repeated dirty rows cannot repaint a stationary cursor.
    uint16_t value = 'A';
    update(0, &value, 1, 3);
    assert(paints == 1);
    update(3, &value, 1, 3);
    assert(paints == 1 && overlay[3] == TU_CURSOR_UNDERLINE);
    update(0, cells, 0, 3, TU_CURSOR_BLOCK);
    assert(paints == 1 && overlay[3] == TU_CURSOR_BLOCK);
    update(0, cells, 0, 3, TU_CURSOR_BLOCK);
    assert(paints == 0);
    update(0, cells, 0, 6);
    assert(paints == 2);
    update(0, cells, 0, 8);
    assert(paints == 1);
    uint32_t random = 7;
    for (unsigned n = 0; n < 10000; ++n) {
        random = random * 1664525 + 1013904223;
        const unsigned first = random % 8, count = random / 8 % (9 - first);
        uint16_t source[8];
        for (unsigned i = 0; i < count; ++i)
            source[i] = uint16_t(random >> (i % 16));
        update(first, source, count, random / 64 % 9);
    }
    puts("PASS: display cursor/range coherence, bounded paints and packed/aligned pixels");
}
