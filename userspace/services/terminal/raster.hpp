// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <tunix/terminal_cell.h>
#include <tunix/terminal_cursor.h>

namespace terminal_service {
/** Immutable grayscale strike produced by tools/terminal_font.py. Each mask
 * occupies exactly one terminal cell and is shared by all VTs and colors. */
class FontStrike {
    const uint8_t* masks_{};

public:
    unsigned width{}, height{};

    bool load(const uint8_t* data, size_t bytes) {
        constexpr unsigned glyphs = 95 + 96 + 160;
        if (!data || bytes < 2 || !data[0] || !data[1] ||
            bytes - 2 != size_t(data[0]) * data[1] * glyphs)
            return false;
        width = data[0];
        height = data[1];
        masks_ = data + 2;
        return true;
    }

    const uint8_t* mask(uint32_t cp) const {
        unsigned index = '?' - 32;
        if (cp >= 32 && cp < 127)
            index = cp - 32;
        else if (cp >= 160 && cp < 256)
            index = 95 + cp - 160;
        else if (cp >= 0x2500 && cp < 0x25a0)
            index = 191 + cp - 0x2500;
        return masks_ + size_t(index) * width * height;
    }
};

/** Palette indices are the same VGA attributes retained in the VT grid. */
constexpr unsigned color_component(unsigned color, unsigned bit) {
    if (color == 6 && bit == 2)
        return 85;
    return (color & bit ? 170 : 0) + (color & 8 ? 85 : 0);
}

inline unsigned mixed(unsigned fg, unsigned bg, unsigned coverage) {
    return (fg * coverage + bg * (255 - coverage) + 127) / 255;
}

/** One owner-local cache shared across VTs. Compute the 256 grayscale blends
 * once for each VGA color pair actually used. No per-pixel color arithmetic. */
class ColorRamps {
    uint32_t pixels_[256][256];
    bool valid_[256]{};

public:
    const uint32_t* colors(unsigned fg, unsigned bg) {
        const unsigned index = (bg << 4) | fg;
        if (!valid_[index]) {
            for (unsigned alpha = 0; alpha < 256; ++alpha) {
                auto component = [&](unsigned bit) {
                    return mixed(color_component(fg, bit), color_component(bg, bit), alpha);
                };
                pixels_[index][alpha] = component(4) << 16 | component(2) << 8 | component(1);
            }
            valid_[index] = true;
        }
        return pixels_[index];
    }
};

/** Paint a complete cell into an admitted XRGB8888 surface. The caller
 * bounds the cell against the viewport and supplies the pitch in pixels. */
inline void paint_cell(const FontStrike& strike, ColorRamps& ramps, uint32_t* dst, size_t pitch,
                       tunix_terminal_cell cell, unsigned cursor = TU_CURSOR_NONE) {
    const unsigned attr = tunix_terminal_cell_attribute(cell);
    unsigned fg = attr & 15, bg = attr >> 4;
    if (cursor != TU_CURSOR_NONE && fg == bg)
        fg ^= 7;
    if (cursor == TU_CURSOR_BLOCK) {
        const unsigned swap = fg;
        fg = bg;
        bg = swap;
    }
    auto mask = strike.mask(tunix_terminal_cell_scalar(cell));
    const auto* colors = ramps.colors(fg, bg);
    for (unsigned y = 0; y < strike.height; ++y, dst += pitch) {
        for (unsigned x = 0; x < strike.width; ++x) {
            unsigned alpha = *mask++;
            if ((cursor == TU_CURSOR_BAR && x == 0) ||
                (cursor == TU_CURSOR_UNDERLINE && y + 2 >= strike.height))
                alpha = 255;
            dst[x] = colors[alpha];
        }
    }
}
}
