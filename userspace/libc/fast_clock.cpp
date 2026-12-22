// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/clock_page.hpp>
#include <tunix/checked_copy.h>
#include <tunix.h>
#include <time.h>

namespace {
const tunix::clock::Page* publication;

struct Stamp {
    uint64_t ticks;
    unsigned cpu;
};

Stamp stamp() {
    unsigned low, high, cpu;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
    return {(uint64_t(high) << 32) | low, cpu};
}
}

extern "C" void __tunix_clock_startup(uintptr_t address) {
    publication = reinterpret_cast<const tunix::clock::Page*>(address);
}

extern "C" long __tunix_online_cpus() {
    const auto* p = publication;
    if (!p)
        return -1;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto sequence = __atomic_load_n(&p->sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1)
            continue;
        const auto version = __atomic_load_n(&p->version, __ATOMIC_RELAXED);
        const auto bytes = __atomic_load_n(&p->bytes, __ATOMIC_RELAXED);
        const auto count = __atomic_load_n(&p->cpus, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence != __atomic_load_n(&p->sequence, __ATOMIC_RELAXED))
            continue;
        // Topology metadata is valid even with an unqualified TSC/reference
        // clock. It grants no placement authority and requires no timestamp.
        return version == 1 && bytes == sizeof(*p) && count ? long(count) : -1;
    }
    return -1;
}

/** Positive means handled, zero selects the ordinary syscall, negative is errno.
 * No TLS mutation, allocation or locks: signal handlers use the same read path.
 * The first sample identifies the CPU whose floor is read; the second bounds
 * that floor in time. Migration between them retries instead of mixing CPUs.
 */
extern "C" int __tunix_fast_clock(clockid_t clock, timespec* output) {
    const auto* p = publication;
    if ((clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || !p)
        return 0;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        const auto sequence = __atomic_load_n(&p->sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1)
            continue;
        const auto flags = __atomic_load_n(&p->flags, __ATOMIC_RELAXED);
        if (clock == CLOCK_REALTIME && !(flags & tunix::clock::realtime_valid))
            return 0;
        if (__atomic_load_n(&p->version, __ATOMIC_RELAXED) != 1 ||
            __atomic_load_n(&p->bytes, __ATOMIC_RELAXED) != sizeof(*p) ||
            !(flags & tunix::clock::qualified_tsc))
            return 0;
        const auto first = stamp();
        if (first.cpu >= __atomic_load_n(&p->cpus, __ATOMIC_RELAXED))
            return 0;
        const tunix::clock::Floor* slot;
        if (first.cpu < tunix::clock::maximum_cpus) {
            slot = p->floors + first.cpu;
        } else {
            const auto offset = first.cpu - tunix::clock::maximum_cpus;
            const auto bytes = __atomic_load_n(&p->extra_floor_bytes, __ATOMIC_RELAXED);
            if (offset >= bytes / sizeof(*slot))
                return 0;
            slot = reinterpret_cast<const tunix::clock::Floor*>(p + 1) + offset;
        }
        const auto floor = __atomic_load_n(&slot->ns, __ATOMIC_RELAXED);
        const auto last = stamp();
        const auto cycles = __atomic_load_n(&p->cycles, __ATOMIC_RELAXED);
        const auto base = __atomic_load_n(&p->nanoseconds, __ATOMIC_RELAXED);
        const auto multiplier = __atomic_load_n(&p->multiplier, __ATOMIC_RELAXED);
        const auto shift = __atomic_load_n(&p->shift, __ATOMIC_RELAXED);
        uint64_t utc_epoch = 0, utc_origin = 0;
        if (clock == CLOCK_REALTIME) {
            utc_epoch = __atomic_load_n(&p->realtime_epoch, __ATOMIC_RELAXED);
            utc_origin = __atomic_load_n(&p->realtime_origin, __ATOMIC_RELAXED);
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (first.cpu != last.cpu || sequence != __atomic_load_n(&p->sequence, __ATOMIC_RELAXED))
            continue;
        uint64_t ns;
        if (!tunix::clock::convert(last.ticks, cycles, base, multiplier, shift, floor, ns))
            return 0;
        if (clock == CLOCK_REALTIME) {
            if (ns < utc_origin || ns - utc_origin > UINT64_MAX - utc_epoch)
                return 0;
            ns = utc_epoch + (ns - utc_origin);
        }
        const timespec result{int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
        // Preserve EFAULT/PKU handling rather than faulting inside an ordinary
        // libc store. The checked-copy helper is immutable and syscall-free.
        return tunix_copy_checked(output, &result, sizeof(result)) ? -EFAULT : 1;
    }
    return 0;
}
