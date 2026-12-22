// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/** @file
 * Combined shared-event and descriptor waiting for native dispatch loops.
 * Event wakeups may be spurious: recheck authoritative queues after every return.
 * Keep the shared object and descriptor set alive through the call. A wake or
 * timeout says nothing about whether a submitted operation already had effects.
 * @see [Notification and dependency contracts](service-dependencies.md)
 */
#pragma once
#include <stdint.h>

/// Architectural ceiling. Admission follows the calling descriptor table's
/// effective RLIMIT_NOFILE, as with poll.
#define TUNIX_EVENT_MAX_FDS (1u << 20)

/// Native v1 combined wait. event_address names an aligned readable shared u64;
/// descriptors names count tunix_pollfd records. Deadline is absolute monotonic
/// nanoseconds (UINT64_MAX = infinite, zero = inspect without waiting).
/// Input flags/reserved/event_ready must be zero. Return value counts ready FDs;
/// event_ready separately reports changed state or a possibly spurious futex wake.
struct tunix_event_wait {
    uint32_t version, bytes;
    uint64_t event_address, expected, descriptors; ///< Shared u64 address, prior value, pollfd-array address.
    uint32_t count, flags;
    uint64_t deadline_ns; ///< Absolute monotonic ns; UINT64_MAX infinite, zero nonblocking.
    uint32_t event_ready, reserved; ///< Separate event readiness output and mandatory-zero reserved field.
};

/** V2 combines independently owned shared predicates without granting any
 * publisher access to another publisher's state. Each spec is pinned separately.
 * event_ready is a bitmask; descriptor readiness is still the return value.
 */
// V2/V3 optional observation. On successful return flags retains REPORT_PARK
// and also contains PARKED if this wait switched off its stack on the poll queue.
#define TUNIX_EVENT_REPORT_PARK 1u
#define TUNIX_EVENT_PARKED 2u
/** Optional V2/V3 trailing result when bytes includes this record. Sampled
 * thread CPU nanoseconds. Setup covers key acquisition and subscriptions,
 * retirement covers unsubscribe and descriptor release (page unpins follow).
 * A zero sample count means thread accounting was unavailable. */
struct tunix_event_cost {
    uint64_t samples, setup_ns, retirement_ns, clock_ns;
};
#define TUNIX_EVENT_MAX_WORDS 8u
struct tunix_event_spec {
    uint64_t address, expected;
};
struct tunix_event_wait_many {
    uint32_t version, bytes; ///< Set version=2 and bytes=sizeof this record.
    uint64_t events, event_count, descriptors; ///< Specs array, 1..8 words, pollfd array.
    uint32_t count, flags;
    uint64_t deadline_ns;
    uint32_t event_ready, reserved; ///< Ready-word bitmask; zero on input.
};

/** V3 extends predicate admission to Linux FUTEX_WAITV_MAX. ready_words names
 * a writable bitmap of ceil(event_count / 64) uint64_t words. Predicate i
 * sets bit i % 64 in word i / 64. Inputs and FD results otherwise follow V2.
 */
#define TUNIX_EVENT_VECTOR_MAX_WORDS 128u
struct tunix_event_wait_vector {
    uint32_t version, bytes; ///< Set version=3 and bytes=sizeof this record.
    uint64_t events, event_count, descriptors;
    uint32_t count, flags;
    uint64_t deadline_ns, ready_words;
};

/// Persistent level-triggered descriptor subscriptions. The token is opaque to
/// the kernel. Registration requires POLL rights on the exact descriptor slot.
struct tunix_ready_event {
    uint32_t events, reserved;
    uint64_t token;
};
enum { TUNIX_EVENT_ADD = 1, TUNIX_EVENT_MODIFY = 2, TUNIX_EVENT_DELETE = 3 };
#define TUNIX_EVENT_ONESHOT (1u << 30)
#define TUNIX_EVENT_EDGE (1u << 31)

#ifdef __cplusplus
static_assert(sizeof(tunix_event_wait_many) == 56);
static_assert(sizeof(tunix_event_wait_vector) == 56);
static_assert(sizeof(tunix_event_wait) == 56);
extern "C" {
#endif
/// Low-level wait, no userspace dereference of event_address. Returns -1/errno on error.
int tunix_wait_events(struct tunix_event_wait* request);
/// V2 multi-predicate counterpart; preserves independent backing and FD lifetime.
int tunix_wait_events_many(struct tunix_event_wait_many* request);
/// V3 wait with an independently sized readiness bitmap.
int tunix_wait_events_vector(struct tunix_event_wait_vector* request);
int tunix_event_set_create(unsigned flags);
int tunix_event_set_control(int, unsigned, int, const struct tunix_ready_event*);
int tunix_event_set_wait(int, struct tunix_ready_event*, int, int, const uint64_t*);
#ifdef __cplusplus
}
#endif
