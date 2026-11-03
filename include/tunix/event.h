/** @file
 * Combined shared-event and descriptor waiting for native dispatch loops.
 * Event wakeups may be spurious: recheck authoritative queues after every return.
 * Keep the shared object and descriptor set alive through the call. A wake or
 * timeout says nothing about whether a submitted operation already had effects.
 * @see [Notification and dependency contracts](service-dependencies.md)
 */
#pragma once
#include <stdint.h>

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

#ifdef __cplusplus
static_assert(sizeof(tunix_event_wait) == 56);
extern "C" {
#endif
/// Low-level wait, no userspace dereference of event_address. Returns -1/errno on error.
int tunix_wait_events(struct tunix_event_wait* request);
#ifdef __cplusplus
}
#endif
