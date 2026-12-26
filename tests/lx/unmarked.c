// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A real static image with no SHSTK declaration. Admission must fail before entry.
void _start(void) {
    __builtin_trap();
}
