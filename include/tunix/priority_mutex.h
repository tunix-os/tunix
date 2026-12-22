// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/robust_mutex.h>

/** Private mutex ABI. The ceiling and ownership token share one atomic word. */
#define TU_PMUTEX_OWNER ((UINT64_C(1) << 53) - 1)
#define TU_PMUTEX_CEILING_SHIFT 53
#define TU_PMUTEX_CEILING (UINT64_C(127) << TU_PMUTEX_CEILING_SHIFT)
#define TU_PMUTEX_RESULT_SHIFT 8 /* SET_CEILING returns old ceiling and remaining depth. */

enum {
    TU_PMUTEX_LOCK, TU_PMUTEX_TRYLOCK, TU_PMUTEX_UNLOCK, TU_PMUTEX_LOCK_FOR_UPDATE,
    TU_PMUTEX_SET_CEILING, TU_PMUTEX_CONSISTENT, TU_PMUTEX_WAIT_INHERIT,
};

enum {
    TU_PMUTEX_TYPE = 3,
    TU_PMUTEX_SHARED = 1 << 8,
    TU_PMUTEX_PROTECT = 1 << 9,
    TU_PMUTEX_ROBUST = 1 << 10,
    TU_PMUTEX_INHERIT = 1 << 11,
    TU_PMUTEX_REALTIME = 1 << 12, /**< Realtime absolute deadline for WAIT_INHERIT. */
};
