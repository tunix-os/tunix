#pragma once
#include <stdint.h>

namespace kernel::cache {
/// Per-device watermarks; inputs come from the validated runtime catalog.
struct DirtyLimits {
    unsigned background, hard;
};

constexpr DirtyLimits dirty_limits(unsigned budget, unsigned hard_percent,
                                   unsigned background_percent, unsigned device_cap) {
    const auto percent = budget * hard_percent / 100;
    const auto hard = percent < device_cap ? percent : device_cap;
    const auto background = budget * background_percent / 100;
    return {background < hard ? background : hard - 1, hard};
}

/// Monotonic delay from zero below the soft watermark to the configured cap.
constexpr uint64_t dirty_pause(unsigned dirty, DirtyLimits limits, uint64_t maximum_ns) {
    if (dirty <= limits.background || !maximum_ns)
        return 0;
    if (dirty >= limits.hard)
        return maximum_ns;
    return 1 + (maximum_ns - 1) * (dirty - limits.background) / (limits.hard - limits.background);
}

/** Soft residency budget. Pressure shrinks admission toward the boot reserve;
 * pins/dirty pages can delay application, never force unsafe reclamation. */
constexpr unsigned pressure_budget(uint64_t free, unsigned frames, unsigned current,
                                   unsigned ceiling, unsigned reserve) {
    if (free < reserve)
        return current / 2 > 128 ? current / 2 : 128;
    const auto target = (free + frames) / 16;
    const auto bounded = target < ceiling ? target : ceiling;
    if (bounded < current || free > uint64_t(reserve) * 2)
        return bounded > 128 ? unsigned(bounded) : 128;
    return current;
}
}
