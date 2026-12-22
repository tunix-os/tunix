// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

namespace service_benchmark {
/** Pin the current comparison worker to its ordinal in the admitted CPU set.
 * The compiler omits this path from ordinary service profiles. */
inline bool pin_worker(unsigned ordinal, unsigned& observed) {
    const long configured = sysconf(_SC_NPROCESSORS_CONF);
    if (configured <= 0)
        return false;
    auto count = size_t(configured);
    cpu_set_t* mask;
    size_t bytes;
    for (;;) {
        bytes = CPU_ALLOC_SIZE(count);
        mask = CPU_ALLOC(count);
        if (!mask)
            return false;
        const int error = pthread_getaffinity_np(pthread_self(), bytes, mask);
        if (!error)
            break;
        CPU_FREE(mask);
        // A caller may have a mask sized for a wider possible CPU set.
        if (error != EINVAL || count >= UINT32_MAX)
            return false;
        count = count <= UINT32_MAX / 2 ? count * 2 : UINT32_MAX;
    }

    const auto admitted = CPU_COUNT_S(bytes, mask);
    if (admitted <= 0) {
        CPU_FREE(mask);
        return false;
    }
    ordinal %= unsigned(admitted);
    size_t cpu = 0;
    while (cpu < bytes * 8) {
        if (CPU_ISSET_S(cpu, bytes, mask)) {
            if (!ordinal)
                break;
            --ordinal;
        }
        ++cpu;
    }
    CPU_ZERO_S(bytes, mask);
    CPU_SET_S(cpu, bytes, mask);
    const int error = pthread_setaffinity_np(pthread_self(), bytes, mask);
    CPU_FREE(mask);
    if (error)
        return false;

    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        unsigned low, high;
        asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(observed) : : "memory");
        if (observed == cpu)
            return true;
        sched_yield();
    }
    return false;
}
}
