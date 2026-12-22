// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Private terminal cell-rendering shapes. Visibility is carried by the cursor
 * position (the viewport cell count means hidden); blink timing belongs to terminal-srv. */
enum {
    TU_CURSOR_UNDERLINE = 0,
    TU_CURSOR_BLOCK = 1,
    TU_CURSOR_BAR = 2,
    TU_CURSOR_NONE = 3 ///< Internal base-cell painting only; rejected on the wire.
};
