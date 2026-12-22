// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

/** Values sent in tunix_appearance_v1.desktop_style. */
enum appearance_frame_style {
    APPEARANCE_CLASSIC,
    APPEARANCE_TRACE,
    APPEARANCE_VECTOR,
};

#define TU_APPEARANCE_ACCENT 0x68dcecu

/** Choose legible foreground text for a solid accent swatch. */
static inline uint32_t appearance_accent_ink(uint32_t rgb) {
    const unsigned r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    // Squared channels approximate relative luminance without floating point.
    const unsigned luminance = 21 * r * r + 72 * g * g + 7 * b * b;
    return luminance >= 1200000 ? 0x000000 : 0xffffff;
}
