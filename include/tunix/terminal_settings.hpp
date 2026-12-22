// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::terminal {
/** Accepted speed metadata for the virtual console. No UART is programmed. */
constexpr bool valid_speed(uint32_t speed) {
    switch (speed) {
    case 0: case 50: case 75: case 110: case 134: case 150: case 200:
    case 300: case 600: case 1200: case 1800: case 2400: case 4800:
    case 9600: case 19200: case 38400: case 57600: case 115200: case 230400:
        return true;
    default:
        return false;
    }
}
}
