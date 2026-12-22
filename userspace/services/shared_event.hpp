// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/event.h>
#include <poll.h>
#include <time.h>
#include "directional_event.hpp"
#include "../libc/wait_internal.hpp"

namespace tunix::service {
// One consumer, multiple producers; caller owns shared backing and endpoints.
// All participants must stop accessing state before unmap or reinitialization.
// The 64-bit sequence is the predicate; armed only suppresses needless syscalls.
struct alignas(64) EventState {
    uint64_t sequence = 0;
    uint32_t armed = 0;
};

/** Optional, caller-owned sample for one multi-source wait. Thread CPU
 * timestamps exclude descheduling and the time asleep in the kernel. */
struct WaitObservation {
    bool sample{}, changed_at_scan{}, brief{}, changed_after_brief{};
    uint64_t calibration{}, entry{}, scanned{}, monitored{}, armed{}, returned{}, finished{};
    tunix_event_cost kernel{};

    void stamp(uint64_t& out) const {
        if (!sample)
            return;
        const int saved_errno = errno;
        timespec ts{};
        if (!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts))
            out = uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
        errno = saved_errno;
    }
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
    int notify(bool* kernel_call = nullptr) {
        if (!__atomic_load_n(&state.armed, __ATOMIC_SEQ_CST))
            return 0;
        if (kernel_call)
            *kernel_call = true;
        return futex(reinterpret_cast<uint32_t*>(&state.sequence), TU_FUTEX_WAKE, INT32_MAX,
                     nullptr) < 0
                   ? errno
                   : 0;
    }

    // Publish payload first. Kernel wakes use the existing backing+offset key,
    // so a producer can use a different mapping address from the consumer.
    int publish(bool* kernel_call = nullptr) {
        __atomic_add_fetch(&state.sequence, uint64_t(1), __ATOMIC_SEQ_CST);
        return notify(kernel_call);
    }

    /** Combine this private cooperative event with independent directional
     * endpoints. Briefly monitor the first peer before arming kernel delivery;
     * all predicates are rechecked after enrollment. No publisher shares this
     * aggregate's writable state. One consumer owns the entire set. */
    int wait_many(uint64_t expected, DirectionalEvent** peers, unsigned peers_count, pollfd* fds,
                  unsigned count, uint64_t deadline, bool& event_ready, bool fast_rescan = false,
                  bool* kernel_call = nullptr, bool* parked = nullptr,
                  WaitObservation* obs = nullptr) {
        if (peers_count >= TUNIX_EVENT_VECTOR_MAX_WORDS) {
            errno = EINVAL;
            return -1;
        }
        if (obs) {
            obs->stamp(obs->calibration);
            obs->stamp(obs->entry);
        }
        tunix_event_spec local[TUNIX_EVENT_MAX_WORDS];
        const auto words = peers_count + 1;
        const bool wide = words > TUNIX_EVENT_MAX_WORDS;
        auto* specs =
            wide ? static_cast<tunix_event_spec*>(__builtin_alloca(words * sizeof(*local))) : local;
        specs[0] = {uintptr_t(&state.sequence), expected};
        for (unsigned i = 0; i < peers_count; ++i)
            specs[i + 1] = peers[i]->predicate();
        bool changed = false;
        for (unsigned i = 0; i <= peers_count; ++i)
            changed |= __atomic_load_n(reinterpret_cast<const uint64_t*>(specs[i].address),
                                       __ATOMIC_ACQUIRE) != specs[i].expected;
        if (obs) {
            obs->changed_at_scan = changed;
            obs->stamp(obs->scanned);
        }
        if (deadline && !changed) {
            if (obs)
                obs->brief = true;
            const auto& primary = specs[peers_count ? 1 : 0];
            sync::brief_wait(reinterpret_cast<uint32_t*>(primary.address),
                             uint32_t(primary.expected));
        }
        if (obs)
            obs->stamp(obs->monitored);
        // NIC loops independently inspect control descriptors at bounded busy
        // intervals. They may rescan an already changed event without entering
        // the kernel; ordinary callers retain unconditional FD inspection.
        if (fast_rescan) {
            for (unsigned i = 0; i <= peers_count; ++i)
                if (__atomic_load_n(reinterpret_cast<const uint64_t*>(specs[i].address),
                                    __ATOMIC_ACQUIRE) != specs[i].expected) {
                    for (unsigned fd = 0; fd < count; ++fd)
                        fds[fd].revents = 0;
                    if (obs) {
                        obs->changed_after_brief = obs->brief;
                        obs->stamp(obs->finished);
                    }
                    event_ready = true;
                    return 0;
                }
        }
        __atomic_exchange_n(&state.armed, 1u, __ATOMIC_SEQ_CST);
        unsigned armed = 0;
        for (; armed < peers_count; ++armed)
            if (const int error = peers[armed]->arm()) {
                while (armed)
                    peers[--armed]->disarm();
                __atomic_exchange_n(&state.armed, 0u, __ATOMIC_SEQ_CST);
                errno = error;
                return -1;
            }
        const unsigned flags = parked ? TUNIX_EVENT_REPORT_PARK : 0;
        if (kernel_call)
            *kernel_call = true;
        if (obs)
            obs->stamp(obs->armed);
        int result;
        if (wide) {
            uint64_t ready[(TUNIX_EVENT_VECTOR_MAX_WORDS + 63) / 64]{};

            struct {
                tunix_event_wait_vector header;
                tunix_event_cost cost;
            } record;

            auto& request = record.header;
            request = {3,     sizeof(request), uintptr_t(specs), words,           uintptr_t(fds),
                       count, flags,           deadline,         uintptr_t(ready)};
            if (obs && obs->sample)
                request.bytes = sizeof(record);
            result = tunix_wait_events_vector(&request);
            if (obs && obs->sample && result >= 0)
                obs->kernel = record.cost;
            if (parked)
                *parked = result >= 0 && (request.flags & TUNIX_EVENT_PARKED);
            event_ready = false;
            for (unsigned i = 0; i < (words + 63) / 64; ++i)
                event_ready |= ready[i] != 0;
        } else {
            struct {
                tunix_event_wait_many header;
                tunix_event_cost cost;
            } record;

            auto& request = record.header;
            request = {2,     sizeof(request), uintptr_t(specs), words, uintptr_t(fds),
                       count, flags,           deadline,         0,     0};
            if (obs && obs->sample)
                request.bytes = sizeof(record);
            result = tunix_wait_events_many(&request);
            if (obs && obs->sample && result >= 0)
                obs->kernel = record.cost;
            if (parked)
                *parked = result >= 0 && (request.flags & TUNIX_EVENT_PARKED);
            event_ready = request.event_ready;
        }
        if (obs)
            obs->stamp(obs->returned);
        while (armed)
            peers[--armed]->disarm();
        __atomic_exchange_n(&state.armed, 0u, __ATOMIC_SEQ_CST);
        if (obs)
            obs->stamp(obs->finished);
        return result;
    }

    // Capture expected BEFORE scanning covered queues. Only call wait after that
    // scan finds no work. FD readiness/closure is sampled by the kernel even if
    // the event changed. Ready counts FDs; event_ready is separate, and either
    // result requires a new queue scan. Deadline zero never performs brief waits.
    int wait(uint64_t expected, pollfd* fds, unsigned count, uint64_t deadline, bool& event_ready) {
        if (deadline && observe() == expected)
            sync::brief_wait(reinterpret_cast<uint32_t*>(&state.sequence), uint32_t(expected));
        __atomic_exchange_n(&state.armed, 1u, __ATOMIC_SEQ_CST);
        tunix_event_wait request{1,        sizeof(request), uintptr_t(&state.sequence),
                                 expected, uintptr_t(fds),  count,
                                 0,        deadline,        0,
                                 0};
        // Kernel enrollment rechecks the full sequence after subscription. The
        // producer either precedes that check or sees armed and wakes the waiter.
        const int result = tunix_wait_events(&request);
        __atomic_exchange_n(&state.armed, 0u, __ATOMIC_SEQ_CST);
        event_ready = request.event_ready;
        return result;
    }
};
}
