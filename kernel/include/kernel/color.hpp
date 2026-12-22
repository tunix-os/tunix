// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::console {
// Values match VGA foreground attributes. VGA keeps a black background; serial
// uses the terminal's default background. Brightness is a foreground bit rather
// than VGA's blinking background bit.
enum class Color : uint8_t {
    black,
    blue,
    green,
    cyan,
    red,
    magenta,
    brown,
    light_gray,
    dark_gray,
    light_blue,
    light_green,
    light_cyan,
    light_red,
    light_magenta,
    yellow,
    white,
};

constexpr Color normalize_color(Color color) {
    return uint8_t(color) <= uint8_t(Color::white) ? color : Color::light_gray;
}
}
