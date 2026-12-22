// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/** Physical-console mode control via a VT descriptor. Query is observational.
 * Mode changes require machine administration and affect that console output. */
#define TU_DISPLAY_CONSOLE_IOCTL 0x54554404u
enum { TU_DISPLAY_CONSOLE_QUERY = 1, TU_DISPLAY_CONSOLE_SET };
struct tunix_display_console {
    uint32_t version, operation;
    uint32_t width, height; ///< SET supplies pixel dimensions. QUERY returns the current mode.
    uint32_t connector, column, row; ///< QUERY returns the scanout number and its full cell grid.
    uint32_t flexible; ///< QUERY indicates support for driver-validated arbitrary dimensions.
};
