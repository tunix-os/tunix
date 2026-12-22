// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_USAGE_VERSION 1

enum { TU_USAGE_PROCESS = 0, TU_USAGE_THREAD = 1 };

// Initialize version, bytes and kind; reserved must be zero. Self-only access
// is allowed in capability mode. All time fields are nanoseconds; no optional
// validity fields. THREAD returns zero child totals. No process-table layout or
// POSIX tick/timeval representation crosses this native boundary.
struct tunix_usage {
    uint32_t version, bytes, kind, reserved;
    uint64_t sampled_ns, resolution_ns;
    uint64_t user_ns, kernel_ns, children_user_ns, children_kernel_ns;
};
#ifdef __cplusplus
extern "C" {
#endif
int tunix_usage_query(struct tunix_usage*);
#ifdef __cplusplus
}
#endif
