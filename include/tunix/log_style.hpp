// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace tunix::log_style {
/** Presentation shared by the boot console and dmesg. Record severity remains
 * authoritative; message bytes never supply terminal escape sequences. VGA
 * foreground numbers match kernel::console::Color, while SGR resets after tags. */
struct Severity {
    const char* tag;
    uint8_t foreground;
    const char* sgr;
};
inline constexpr Severity levels[]{
    {"[error]", 12, "\033[91m"}, {"[warn]", 14, "\033[93m"},
    {"[info]", 11, "\033[96m"}, {"[debug]", 10, "\033[92m"},
    {"[trace]", 8, "\033[90m"},
};
}
