// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

/* Private libc/kernel ABI. Tagged entries point to an aligned state/next pair.
 * The low bit selects an object-relative futex key for shared mutexes. */
#define TU_AT_ROBUST_UNLOCK_V1 0x54550007UL
#define TU_ROBUST_SHARED 1UL
#define TU_ROBUST_TAG (1ULL << 63)
#define TU_ROBUST_WAITERS (1ULL << 62)
#define TU_ROBUST_DIED (1ULL << 61)
#define TU_ROBUST_BROKEN (1ULL << 60)
#define TU_ROBUST_OWNER (TU_ROBUST_BROKEN - 1)

struct tunix_robust_head {
    uintptr_t first;
    uintptr_t pending;
};

struct tunix_robust_node {
    uint64_t state;
    uintptr_t next;
};
