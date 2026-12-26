// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once

#include <tunix/clock_page.hpp>

namespace tunix::clock {
struct Stamp {
    uint64_t ticks;
    unsigned cpu;
};

inline Stamp stamp() {
    unsigned low, high, cpu;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
    return {(uint64_t(high) << 32) | low, cpu};
}

/** Shared by native libc and the Linux vDSO. The first sample selects
 * the CPU-local floor. The second bounds it in time. Never mix floors
 * across migration or an anchor update. On failure use a syscall.
 * No locks, allocation or TLS, including in signal handlers.
 */
inline bool sample(const Page* p, bool realtime, uint64_t& result) {
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto sequence = __atomic_load_n(&p->sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1)
            continue;
        const auto flags = __atomic_load_n(&p->flags, __ATOMIC_RELAXED);
        if (realtime && !(flags & tunix::clock::realtime_valid))
            return false;
        if (__atomic_load_n(&p->version, __ATOMIC_RELAXED) != 1 ||
            __atomic_load_n(&p->bytes, __ATOMIC_RELAXED) != sizeof(*p) ||
            !(flags & tunix::clock::qualified_tsc))
            return false;
        const auto first = stamp();
        if (first.cpu >= __atomic_load_n(&p->cpus, __ATOMIC_RELAXED))
            return false;
        const tunix::clock::Floor* slot;
        if (first.cpu < tunix::clock::maximum_cpus) {
            slot = p->floors + first.cpu;
        } else {
            const auto offset = first.cpu - tunix::clock::maximum_cpus;
            const auto bytes = __atomic_load_n(&p->extra_floor_bytes, __ATOMIC_RELAXED);
            if (offset >= bytes / sizeof(*slot))
                return false;
            slot = reinterpret_cast<const tunix::clock::Floor*>(p + 1) + offset;
        }
        const auto floor = __atomic_load_n(&slot->ns, __ATOMIC_RELAXED);
        const auto last = stamp();
        const auto cycles = __atomic_load_n(&p->cycles, __ATOMIC_RELAXED);
        const auto base = __atomic_load_n(&p->nanoseconds, __ATOMIC_RELAXED);
        const auto multiplier = __atomic_load_n(&p->multiplier, __ATOMIC_RELAXED);
        const auto shift = __atomic_load_n(&p->shift, __ATOMIC_RELAXED);
        uint64_t utc_epoch = 0, utc_origin = 0;
        if (realtime) {
            utc_epoch = __atomic_load_n(&p->realtime_epoch, __ATOMIC_RELAXED);
            utc_origin = __atomic_load_n(&p->realtime_origin, __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (first.cpu != last.cpu || sequence != __atomic_load_n(&p->sequence, __ATOMIC_RELAXED))
            continue;
        uint64_t ns;
        if (!tunix::clock::convert(last.ticks, cycles, base, multiplier, shift, floor, ns))
            return false;
        if (realtime) {
            if (ns < utc_origin || ns - utc_origin > UINT64_MAX - utc_epoch)
                return false;
            ns = utc_epoch + (ns - utc_origin);
        }
        result = ns;
        return true;
    }
    return false;
}
} // namespace tunix::clock
