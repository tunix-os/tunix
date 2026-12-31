// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

/* Diagnostics for quiescent test/benchmark phases. Selection never enables an
 * unqualified instruction. Counters are thread-local and omitted in production. */
enum { TUNIX_SYNC_AUTO, TUNIX_SYNC_PARK, TUNIX_SYNC_PAUSE, TUNIX_SYNC_MWAITX, TUNIX_SYNC_WAITPKG };

struct tunix_runtime_stats {
    uint64_t mapped_bytes, peak_mapped_bytes, live_threads, peak_live_threads;
};

struct tunix_sync_stats {
    uint64_t waits, wakes, hardware_attempts, pauses;
};
#ifdef __cplusplus
extern "C" {
#endif
#if TUNIX_SELF_TESTS || TUNIX_PERF_TESTS
int tunix_sync_set_wait(int);
void tunix_sync_get_stats(struct tunix_sync_stats*, int reset);
void tunix_thread_runtime_stats(struct tunix_runtime_stats*);
#endif
/* Fault-contained startup execution result, gated by a qualified common TSC.
 * This does not prove useful sleep duration or monitored-store wake behavior. */
uint64_t tunix_sync_usable_waits(void);

/** Attempt one time-bounded hardware wait on an aligned word in coherent
 * write-back memory. Keep the mapping live across the call. Never use MMIO.
 * Returns 1 if the qualified monitor path ran and 0 if unavailable or
 * misaligned. Neither value implies that the word changed. Recheck the
 * predicate with acquire ordering and retain a parking or IRQ path.
 * No syscall, software spin or cancellation point.
 */
int tunix_monitor32(const volatile uint32_t* word, uint32_t expected);

enum tunix_wait_kind { TUNIX_WAIT_EVENT, TUNIX_WAIT_LOCK };

/** Wait for a private, aligned 32-bit word using libc's adaptive pthread policy.
 * The caller owns the storage across the call and must loop on its atomic
 * predicate, including after a wake or EINTR. Pass an absolute CLOCK_MONOTONIC
 * deadline or NULL. Returns zero on wake or a positive error number including
 * EAGAIN (value changed), EINTR, ETIMEDOUT or EINVAL. No cancellation point.
 * Publish the new value with release ordering before tunix_wake32().
 */
int tunix_wait32(uint32_t* word, uint32_t expected, const struct timespec* deadline,
                 enum tunix_wait_kind kind);

/** Wake up to count private waiters on a live word. Use INT_MAX to broadcast.
 * Returns the number awakened or -1 with errno set. Hardware waiters observe
 * the preceding store directly and do not contribute to this count.
 */
int tunix_wake32(uint32_t* word, int count);
#ifdef __cplusplus
}
#endif
