#pragma once
#include <tunix.h>

namespace tunix::sync {
void initialize_wait(); // Single-threaded startup, before any application constructor.
// Handoffs have measured hardware-wait gains; lock contention remains PAUSE.
void brief_wait(uint32_t*, uint32_t, bool handoff = false);
int park(uint32_t*, uint32_t, const timespec* = nullptr, bool shared = false);
int park64(uint64_t*, uint64_t, const timespec* = nullptr, bool shared = true);
void wake(uint32_t*, unsigned = 1, bool shared = false);
int deadline(clockid_t, const timespec*);

inline uint32_t load(const uint32_t* p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}

// Short per-object metadata lock. No public pthread/bootstrap dependencies.
struct Lock {
    uint32_t state;

    void lock(bool handoff = false, bool shared = false) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&state, &expected, 1, false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED))
            return;
        brief_wait(&state, expected, handoff);
        while (__atomic_exchange_n(&state, 2, __ATOMIC_ACQUIRE))
            park(&state, 2, nullptr, shared);
    }

    void unlock(bool shared = false) {
        if (__atomic_exchange_n(&state, 0, __ATOMIC_RELEASE) == 2)
            wake(&state, 1, shared);
    }
};
}
