// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/event.h>

// Optional high-resolution extension. Existing driver launch contracts
// use event.h and keep their original millisecond timeout semantics.
#ifdef __cplusplus
extern "C" {
#endif
/** Like tunix_event_set_wait, with an absolute monotonic deadline in ns.
 * Zero inspects without blocking and UINT64_MAX waits indefinitely. Returns
 * the ready count, zero on expiry, or -1 with errno set. On interruption,
 * callers can retry with the same deadline without extending the interval. */
int tunix_event_set_wait_until(int set, struct tunix_ready_event* events, int capacity,
                               uint64_t deadline_ns, const uint64_t* signal_mask);
#ifdef __cplusplus
}
#endif
