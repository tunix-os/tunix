#pragma once
#include <stdint.h>

// Native v1 combined wait. event_address names an aligned readable shared u64;
// descriptors names count tunix_pollfd records. Deadline is absolute monotonic
// nanoseconds (UINT64_MAX = infinite, zero = inspect without waiting).
// Input flags/reserved/event_ready must be zero. Return value counts ready FDs;
// event_ready separately reports changed state or a possibly spurious futex wake.
struct tunix_event_wait {
    uint32_t version, bytes;
    uint64_t event_address, expected, descriptors;
    uint32_t count, flags;
    uint64_t deadline_ns;
    uint32_t event_ready, reserved;
};

#ifdef __cplusplus
static_assert(sizeof(tunix_event_wait) == 56);
extern "C" {
#endif
// Low-level wait, no userspace dereference of event_address. Returns -1/errno.
int tunix_wait_events(struct tunix_event_wait* request);
#ifdef __cplusplus
}
#endif
