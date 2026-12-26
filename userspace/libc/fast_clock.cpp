// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "read_clock.hpp"
#include <tunix/checked_copy.h>
#include <tunix.h>
#include <time.h>

namespace {
const tunix::clock::Page* publication;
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

/** Positive means handled, zero selects the ordinary syscall, negative is errno. */
extern "C" int __tunix_fast_clock(clockid_t clock, timespec* output) {
    uint64_t ns;
    if ((clock != CLOCK_MONOTONIC && clock != CLOCK_REALTIME) || !publication ||
        !tunix::clock::sample(publication, clock == CLOCK_REALTIME, ns))
        return 0;
    const timespec result{int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
    // Preserve EFAULT and PKU handling even on a successful fast read.
    return tunix_copy_checked(output, &result, sizeof(result)) ? -EFAULT : 1;
}
