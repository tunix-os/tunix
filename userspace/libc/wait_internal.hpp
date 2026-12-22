// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>

namespace tunix::sync {
void initialize_wait(); // Single-threaded startup, before any application constructor.
enum class WaitKind { event, lock };
enum class Cancellation { disabled, deferred };
// Qualified hardware waits for events; WAITPKG lock acquisition prefers PAUSE.
void brief_wait(uint32_t*, uint32_t, WaitKind = WaitKind::event);
// Monitor a 64-bit publication once, with a bounded timer. Recheck the
// whole word after return. False when no qualified hardware wait exists.
bool wait_publication(const uint64_t* position, uint64_t expected);
int park(uint32_t*, uint32_t, const timespec* = nullptr, bool shared = false,
         clockid_t clock = CLOCK_MONOTONIC, Cancellation = Cancellation::disabled);
int park64(uint64_t*, uint64_t, const timespec* = nullptr, bool shared = true,
           clockid_t clock = CLOCK_MONOTONIC, Cancellation = Cancellation::disabled);
void wake(uint32_t*, unsigned = 1, bool shared = false);
int deadline(clockid_t, const timespec*);

inline uint32_t load(const uint32_t* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

// Short per-object metadata lock. No public pthread/bootstrap dependencies.
struct Lock {
    uint32_t state;

    void lock(bool shared = false) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&state, &expected, 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return;
        brief_wait(&state, expected);
        while (__atomic_exchange_n(&state, 2, __ATOMIC_ACQUIRE)) {
            const int error = park(&state, 2, nullptr, shared);
            // A destroyed/truncated internal lock cannot be repaired by retry.
            // This void internal API has no error channel; fail the caller rather
            // than spin indefinitely on invalid synchronization storage.
            if (error && error != EINTR && error != EAGAIN)
                __builtin_trap();
        }
    }

    void unlock(bool shared = false) {
        if (__atomic_exchange_n(&state, 0, __ATOMIC_RELEASE) == 2)
            wake(&state, 1, shared);
    }
};
}
