// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// Only sent over the test child's private pipe. Never put VAs in the boot log.
struct ExecLayout {
    enum Index { image, interpreter, dso, stack, tls, shadow, heap, mapping, helper, jit, count };

    uintptr_t address[count];
};
