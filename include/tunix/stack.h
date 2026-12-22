// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

enum { TU_ARCH_MAIN_STACK = 0x5107 };

/** Main stack boundaries at query time. Excludes the moving guard gap. */
struct tunix_stack_extent {
    uintptr_t base;
    size_t bytes;
};
