// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Private terminal display cell. The low 24 bits carry a Unicode scalar
 * and the high byte carries the existing VGA-compatible color attributes. */
typedef uint32_t tunix_terminal_cell;

static inline tunix_terminal_cell tunix_make_terminal_cell(uint32_t scalar, uint8_t attribute) {
    return scalar | ((uint32_t)attribute << 24);
}

static inline uint32_t tunix_terminal_cell_scalar(tunix_terminal_cell cell) {
    return cell & UINT32_C(0xffffff);
}

static inline uint8_t tunix_terminal_cell_attribute(tunix_terminal_cell cell) {
    return (uint8_t)(cell >> 24);
}
