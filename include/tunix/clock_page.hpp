// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_AT_CLOCK_V1 0x54550006UL

namespace tunix::clock {
/** Read-only native clock publication, installed by the kernel through auxv.
 * Metadata is sequence-protected; each CPU alone writes its cache-line floor.
 * No userspace field is trusted by the kernel. CPU indices are RDTSCP AUX IDs.
 * @see [Fast clocks](fast-clock.md)
 */
constexpr uintptr_t auxiliary = TU_AT_CLOCK_V1;
constexpr uint64_t qualified_tsc = 1;
constexpr uint64_t realtime_valid = 2;
constexpr unsigned maximum_cpus = 32;

struct alignas(64) Floor {
    uint64_t ns{}; ///< Canonical monotonic floor, written only by this CPU in kernel context.
    uint64_t reserved[7]{};
};

struct alignas(4096) Page {
    uint32_t version = 1, bytes = 4096;
    uint64_t sequence{}; ///< Even metadata generation; odd means an update is in progress.
    uint64_t flags{}; ///< Atomic selector; qualification and RTC availability are distinct bits.
    uint32_t cpus{}, shift = 24;
    uint64_t cycles{}; ///< TSC tick origin.
    uint64_t nanoseconds{}; ///< Monotonic nanoseconds at cycles.
    uint64_t multiplier{}; ///< Fixed-point nanoseconds per tick, with shift fractional bits.
    uint64_t realtime_epoch{}; ///< UTC nanoseconds at realtime_origin.
    uint64_t realtime_origin{}; ///< Monotonic/reference nanoseconds at the current UTC anchor.
    // Optional read-only pages immediately after this v1 header. Older libc
    // falls back on high CPU IDs. A zero length preserves the original layout.
    uint64_t extra_floor_bytes{};
    uint64_t reserved[6]{};
    Floor floors[maximum_cpus];
};

static_assert(sizeof(Page) == 4096);
static_assert(__builtin_offsetof(Page, floors) == 128);

/** Overflow-checked conversion shared by host tests and libc. The kernel uses
 * the same epoch and fixed-point scale; unsupported metadata selects syscall. */
inline bool convert(uint64_t ticks, uint64_t origin, uint64_t base, uint64_t multiplier,
                    unsigned shift, uint64_t floor, uint64_t& result) {
    if (ticks < origin || !multiplier || shift != 24)
        return false;
    const auto delta = (static_cast<unsigned __int128>(ticks - origin) * multiplier) >> shift;
    if (delta > UINT64_MAX - base)
        return false;
    result = base + uint64_t(delta);
    if (result < floor)
        result = floor;
    return true;
}
}
