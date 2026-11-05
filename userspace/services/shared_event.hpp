#pragma once
#include <tunix.h>
#include <tunix/event.h>
#include <poll.h>
#include "../libc/wait_internal.hpp"

namespace tunix::service {
// One consumer, multiple producers; caller owns shared backing and endpoints.
// All participants must stop accessing state before unmap or reinitialization.
// The 64-bit sequence is the predicate; armed only suppresses needless syscalls.
struct alignas(64) EventState {
    uint64_t sequence = 0;
    uint32_t armed = 0;
};

struct SharedEvent {
    EventState& state;

    uint64_t observe() const {
        return __atomic_load_n(&state.sequence, __ATOMIC_ACQUIRE);
    }

    // Advisory notification for an already published generation. Only the
    // consumer disarms: a delayed producer from BEFORE the consumer's capture
    // must not consume a newly armed wait and lose all subsequent wakeups.
    // Duplicate wakes are harmless; the kernel coalesces subscription readiness.
    int notify() {
        if (!__atomic_load_n(&state.armed, __ATOMIC_SEQ_CST))
            return 0;
        return futex(reinterpret_cast<uint32_t*>(&state.sequence), TU_FUTEX_WAKE,
                     INT32_MAX, nullptr) < 0 ? errno : 0;
    }

    // Publish payload first. Kernel wakes use the existing backing+offset key,
    // so a producer can use a different mapping address from the consumer.
    int publish() {
        __atomic_add_fetch(&state.sequence, uint64_t(1), __ATOMIC_SEQ_CST);
        return notify();
    }

    // Capture expected BEFORE scanning covered queues. Only call wait after that
    // scan finds no work. FD readiness/closure is sampled by the kernel even if
    // the event changed. Ready counts FDs; event_ready is separate, and either
    // result requires a new queue scan. Deadline zero never performs brief waits.
    int wait(uint64_t expected, pollfd* fds, unsigned count, uint64_t deadline,
             bool& event_ready) {
        if (deadline && observe() == expected)
            sync::brief_wait(reinterpret_cast<uint32_t*>(&state.sequence), uint32_t(expected));
        __atomic_exchange_n(&state.armed, 1u, __ATOMIC_SEQ_CST);
        tunix_event_wait request{1, sizeof(request), uintptr_t(&state.sequence), expected,
                                 uintptr_t(fds), count, 0, deadline, 0, 0};
        // Kernel enrollment rechecks the full sequence after subscription. The
        // producer either precedes that check or sees armed and wakes the waiter.
        const int result = tunix_wait_events(&request);
        __atomic_exchange_n(&state.armed, 0u, __ATOMIC_SEQ_CST);
        event_ready = request.event_ready;
        return result;
    }
};
}
