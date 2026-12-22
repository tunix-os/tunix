// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// A relative relocation and a version requirement in a private DSO.
static int value = 58;
static int* volatile slot = &value;

int private_value(void) {
    return *slot;
}
